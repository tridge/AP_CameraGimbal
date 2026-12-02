import test from 'node:test';
import assert from 'node:assert/strict';
import { DetectionLog, detectionLabel } from '../src/domain/detections.js';

const report = (seq, id, flags, extra = {}) => ({
  seq,
  id,
  flags,
  lat: -35.1 + id * 0.001,
  lon: 149.2,
  alt_m: 600,
  peak_c: 300 + seq,
  gap_c: 40,
  utc_us: 1795000000000000 + seq,
  ...extra,
});
const frame = (pts, detections) => ({
  id: Math.round(pts * 10),
  pts,
  thermalMetadata: detections === undefined ? {} : { detections },
});

test('reports repeated over frames are taken once, and objects are as last reported', () => {
  const log = new DetectionLog(),
    frames = [
      frame(1),
      frame(1.2, [report(1, 1, 1)]),
      frame(1.4, [report(1, 1, 1), report(2, 2, 1)]),
      frame(2.4, [report(2, 2, 1), report(3, 1, 0, { lat: -35.0985 })]),
      frame(6, [report(4, 1, 2, { lat: -35.0985 })]),
    ];
  assert.equal(log.scan(frames), true);
  assert.deepEqual(
    log.reports.map((r) => [r.seq, r.pts]),
    [
      [1, 1.2],
      [2, 1.4],
      [3, 2.4],
      [4, 6],
    ],
  );
  assert.deepEqual(log.at(1), []);
  assert.deepEqual(
    log.at(1.3).map((o) => [o.id, o.lost, o.reports]),
    [[1, false, 1]],
  );
  const [first, second] = log.at(3);
  assert.deepEqual([first.id, first.lat, first.reports, first.firstPts], [1, -35.0985, 2, 1.2]);
  assert.deepEqual([second.id, second.peakC, second.altMsl], [2, 302, 600]);
  assert.equal(log.at(6)[0].lost, true);
  assert.equal(detectionLabel(log.at(6)[0]), 'D1 304 °C (lost)');
  // nothing new: no change
  assert.equal(log.scan(frames), false);
  // a live recording grows at the end
  frames.push(frame(7, [report(5, 3, 1, { peak_c: null })]));
  assert.equal(log.scan(frames), true);
  assert.equal(detectionLabel(log.at(7)[2]), 'D3');
});

test('a camera that restarted numbers its objects again', () => {
  const log = new DetectionLog();
  log.scan([
    frame(1, [report(7, 4, 1)]),
    frame(9, [report(1, 1, 1)]),
    frame(10, [report(2, 1, 0)]),
  ]);
  assert.deepEqual(
    log.at(10).map((o) => [o.key, o.reports]),
    [
      ['0:4', 1],
      ['1:1', 2],
    ],
  );
});

test('another frame list, or one that changed underneath, is read again from the start', () => {
  const log = new DetectionLog(),
    frames = [frame(1, [report(1, 1, 1)]), frame(2, [report(2, 2, 1)])];
  log.scan(frames);
  log.scan([frame(1, [report(1, 5, 1)])]);
  assert.deepEqual(
    log.at(5).map((o) => o.id),
    [5],
  );
  log.scan(frames);
  frames.splice(0, 1);
  frames.push(frame(3));
  log.scan(frames);
  assert.deepEqual(
    log.at(5).map((o) => o.id),
    [2],
  );
});

test('malformed reports are left out', () => {
  const log = new DetectionLog();
  log.scan([
    frame(1, 'none'),
    frame(2, [null, { seq: 1 }, report(2, 1, 1, { lat: 95 }), report(3, 2, 1, { lon: 'x' })]),
    frame(3, [report(4, 6, 1)]),
  ]);
  assert.deepEqual(
    log.at(9).map((o) => o.id),
    [6],
  );
});

test('a first report of an object already known is a camera that restarted', () => {
  const log = new DetectionLog();
  // it had already sent more reports than before when the stream came back
  log.scan([
    frame(1, [report(3, 1, 1)]),
    frame(2, [report(4, 1, 0)]),
    frame(9, [report(7, 1, 1), report(8, 2, 1)]),
    frame(10, [report(7, 1, 1), report(8, 2, 1), report(9, 1, 0)]),
  ]);
  assert.deepEqual(
    log.at(10).map((o) => [o.key, o.reports]),
    [
      ['0:1', 2],
      ['1:1', 2],
      ['1:2', 1],
    ],
  );
  // an object seen again after it was lost keeps its ID without the first-report flag
  const same = new DetectionLog();
  same.scan([
    frame(1, [report(1, 1, 1)]),
    frame(5, [report(2, 1, 2)]),
    frame(9, [report(3, 1, 0)]),
  ]);
  assert.deepEqual(
    same.at(10).map((o) => [o.key, o.reports, o.lost]),
    [['0:1', 3, false]],
  );
});

test('a camera that restarted quickly reuses a number for another report', () => {
  const log = new DetectionLog(),
    run = (pts, epoch, seq, id, image_ms, lat) => ({
      ...frame(pts, [report(seq, id, 1, { image_ms, lat })]),
      epoch,
    });
  log.scan([
    run(1, 0, 1, 1, 13000, -35.1),
    run(1.2, 0, 1, 1, 13000, -35.1),
    run(9, 1, 1, 1, 1000, -35.2),
  ]);
  assert.deepEqual(
    log.at(10).map((o) => [o.key, o.lat]),
    [
      ['0:1', -35.1],
      ['1:1', -35.2],
    ],
  );
});

test('a capture clock reset separates runs when the first reports were missed', () => {
  const log = new DetectionLog(),
    captured = (pts, epoch, captureUs, detections) => {
      const f = frame(pts, detections);
      f.epoch = epoch;
      f.thermalMetadata.capture_monotonic_us = captureUs;
      return f;
    };
  const frames = [
    captured(1, 0, 5000000, [report(1, 1, 1)]),
    captured(9, 1, 13000000, [report(3, 1, 0)]),
  ];
  log.scan(frames);
  frames.push(captured(20, 2, 2000000, []), captured(32, 2, 14000000, [report(8, 1, 0)]));
  log.scan(frames);
  assert.deepEqual(
    log.at(32).map((o) => [o.key, o.reports]),
    [
      ['0:1', 2],
      ['1:1', 1],
    ],
  );
});

test('the objects in view are the same list until another report comes into view', () => {
  const log = new DetectionLog(),
    frames = [frame(1, [report(1, 1, 1)]), frame(3, [report(2, 2, 1)])];
  log.scan(frames);
  const first = log.at(1.5);
  assert.equal(log.at(2.5), first);
  assert.notEqual(log.at(3), first);
  // a seek back is worked out again, to the same answer
  assert.deepEqual(log.at(1), first);
  frames.push(frame(4, [report(3, 1, 2)]));
  log.scan(frames);
  assert.notEqual(log.at(5), log.at(3.5));
  assert.equal(log.at(5)[0].lost, true);
});
