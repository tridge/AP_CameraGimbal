import test from 'node:test';
import assert from 'node:assert/strict';
import { openMedia } from '../src/media/containers.js';
import { LiveRecorder, segmentUid } from '../src/media/matroska-live.js';
import { LiveStore } from '../src/media/live-store.js';
import { LiveSource } from '../src/media/live-source.js';
import { InsetView, frameBefore } from '../src/ui/inset-view.js';
import {
  headBytes,
  join,
  liveCluster,
  liveHead,
  muxHead,
  videoCluster,
} from './helpers/live-stream.js';

function recorder() {
  const clock = { now: 1e6 };
  const store = new LiveStore({ segmentBytes: 256 });
  return { store, clock, rec: new LiveRecorder({ store, now: () => clock.now }) };
}
const brief = (frames) => frames.map((f) => [f.trackId, f.id, f.pts, f.decodable]);
// video frames v0 (key) v1 v2 then v3 (key) v4, with thermal frames between
const run = (uid = 1) =>
  join(
    headBytes(muxHead(uid)),
    videoCluster(1000, 0, true),
    liveCluster(1010, 0),
    videoCluster(1033, 1),
    videoCluster(1066, 2),
    liveCluster(1210, 1),
  );
const later = [videoCluster(1330, 3, true), liveCluster(1410, 2), videoCluster(1440, 4)];

test('the combined stream indexes each track on its own, and reopens as a two-track file', async () => {
  const { rec, store } = recorder();
  rec.beginConnection();
  const out = await rec.feed(run());
  assert.deepEqual(
    out.tracks.map((t) => [t.id, t.codec]),
    [
      [2, 'avc'],
      [1, 'ffv1'],
    ],
  );
  assert.deepEqual(brief(out.frames), [
    [2, 0, 1, true],
    [1, 0, 1.01, true],
    [2, 1, 1.033, true],
    [2, 2, 1.066, true],
    [1, 1, 1.21, true],
  ]);
  assert.deepEqual(
    out.frames.filter((f) => f.trackId === 2).map((f) => f.keyframe),
    [true, false, false],
  );
  assert.ok(out.frames.find((f) => f.trackId === 1).thermalMetadata);
  // video frames take the temperature of the thermal frame before them, for the map track
  assert.deepEqual(
    out.frames.filter((f) => f.trackId === 2).map((f) => f.thermalMaximumC),
    [undefined, 20, 20],
  );
  const { parts } = await store.snapshot(),
    source = await openMedia(new Blob(parts));
  for await (const batch of source.index()) void batch;
  assert.deepEqual(source.tracks.map((t) => t.codec).sort(), ['avc', 'ffv1']);
});

test('a rejoin of the same mux run drops the replay and keeps the pictures decodable', async () => {
  const { rec, clock } = recorder();
  rec.beginConnection();
  await rec.feed(run());
  clock.now += 2000;
  rec.beginConnection();
  // the relay starts again at the keyframe: everything held comes round once more
  const again = await rec.feed(join(run(), videoCluster(1250, 3)));
  assert.equal(again.tracks, undefined);
  assert.deepEqual(brief(again.frames), [[2, 3, 1.25, true]]);
  assert.equal(rec.epoch, 0);
});

test('a rejoin past what is held waits for a keyframe on the video track only', async () => {
  const { rec, clock } = recorder();
  rec.beginConnection();
  await rec.feed(run());
  clock.now += 9000;
  rec.beginConnection();
  // joined at a thermal frame: the relay had no video keyframe left to start from
  const again = await rec.feed(
    join(
      headBytes(muxHead()),
      liveCluster(9000, 5),
      videoCluster(9010, 7),
      videoCluster(9040, 8, true),
      videoCluster(9070, 9),
    ),
  );
  // the picture whose references were lost is not kept: a saved file would offer it
  assert.deepEqual(brief(again.frames), [
    [1, 2, 9, true],
    [2, 3, 9.04, true],
    [2, 4, 9.07, true],
  ]);
});

test('a mux restart with a new thermal TrackUID starts a new epoch whatever its timestamps', async () => {
  const { rec, clock } = recorder();
  rec.beginConnection();
  await rec.feed(run(1));
  clock.now += 500;
  rec.beginConnection();
  // later timestamps than those held, as a mux restarted on the same clock could give
  const again = await rec.feed(join(headBytes(muxHead(2)), videoCluster(1300, 0), ...later));
  assert.equal(rec.epoch, 1);
  assert.deepEqual(
    again.frames.map((f) => [f.trackId, f.epoch, f.decodable]),
    [
      [2, 1, true],
      [1, 1, true],
      [2, 1, true],
    ],
  );
  const stamps = again.frames.map((f) => f.pts);
  assert.ok(stamps[0] > 1.21, 'placed after the frames held');
  assert.equal(segmentUid(muxHead(2).info), '02'.repeat(16));
});

test("a camera's own thermal stream names no mux run", () => {
  assert.equal(segmentUid(liveHead().info), null);
});

function fakeSource() {
  const worker = { postMessage() {}, terminate() {} },
    socket = class {
      close() {}
    },
    batches = [];
  const source = new LiveSource(new URL('wss://relay.test:1/mux/1,3'), {
    onBatch: (batch) => batches.push(batch),
    WebSocket: socket,
    workerFactory: () => worker,
  });
  const frame = (trackId, id) => ({ trackId, id, pts: id });
  const send = (frames, tracks) =>
    worker.onmessage({
      data: {
        type: 'batch',
        frames,
        tracks,
        connection: 1,
        progress: { format: 'matroska', bytes: 1, epochs: 1 },
      },
    });
  return { source, batches, frame, send };
}

test('a live source opens a combined stream on its video and can show either track', async () => {
  const { source, batches, frame, send } = fakeSource(),
    tracks = [
      { id: 2, codec: 'hevc' },
      { id: 1, codec: 'ffv1' },
    ];
  send([frame(2, 0), frame(1, 0), frame(2, 1)], tracks);
  assert.equal(source.selectedTrackId, 2);
  assert.deepEqual(
    batches[0].frames.map((f) => f.id),
    [0, 1],
  );
  assert.equal(source.frames, source.framesOf(2));
  assert.equal(source.framesOf(1).length, 1);
  // a head repeated on a reconnect does not change what is selected
  source.selectTrack(1);
  send([frame(1, 1)], tracks);
  assert.equal(source.selectedTrackId, 1);
  assert.equal(source.frameCount, 4);
  assert.deepEqual(
    batches[1].frames.map((f) => [f.trackId, f.id]),
    [[1, 1]],
  );
  // new listeners get everything the selected track holds
  const seen = [];
  source.attach({ onBatch: (batch) => seen.push(batch) });
  await null;
  assert.deepEqual(
    seen[0].frames.map((f) => f.id),
    [0, 1],
  );
  assert.equal(seen[0].tracks, tracks);
  source.close();
});

test('a reconnect while waiting for RGB counts frames already recorded on thermal', () => {
  const { source, frame, send } = fakeSource();
  send(
    [frame(1, 0)],
    [
      { id: 2, codec: 'avc' },
      { id: 1, codec: 'ffv1' },
    ],
  );
  assert.equal(source.frames.length, 0);
  assert.equal(source.frameCount, 1);
  source.socket.onclose();
  source.setPassword('retry');
  assert.equal(source.state, 'reconnecting');
  source.socket.onopen();
  assert.equal(source.state, 'reconnecting');
  source.close();
});

test('a single-track live source is unchanged', () => {
  const { source, batches, frame, send } = fakeSource();
  send([frame(1, 0), frame(1, 1)], [{ id: 1, codec: 'ffv1' }]);
  assert.equal(source.selectedTrackId, 1);
  assert.equal(batches[0].frames.length, 2);
  assert.equal(source.frames.length, 2);
  source.close();
});

test('the inset shows the newest thermal frame at or before the video frame', () => {
  const frames = [1, 1.2, 1.4].map((pts) => ({ pts }));
  assert.equal(frameBefore(frames, 0.9), -1);
  assert.equal(frameBefore(frames, 1), 0);
  assert.equal(frameBefore(frames, 1.39), 1);
  assert.equal(frameBefore(frames, 9), 2);
  assert.equal(frameBefore([], 1), -1);
});

test('a new mux run that begins with the Cluster last stored keeps it', async () => {
  const { rec, clock } = recorder();
  rec.beginConnection();
  await rec.feed(join(headBytes(muxHead(1)), videoCluster(1000, 0, true)));
  clock.now += 500;
  rec.beginConnection();
  const again = await rec.feed(join(headBytes(muxHead(2)), videoCluster(1000, 0, true)));
  assert.deepEqual(
    again.frames.map((f) => [f.trackId, f.id, f.epoch]),
    [[2, 1, 1]],
  );
});

// An inset whose decoder resolves when the test says, and which records what it draws.
function inset(frames) {
  const pending = [],
    drawn = [],
    canvas = {
      hidden: true,
      classList: {
        toggle(name, enabled) {
          canvas[name] = enabled;
        },
      },
    };
  const view = new InsetView(canvas, {
    decoderFor: () => ({
      decode: (frame) =>
        new Promise((resolve, reject) =>
          pending.push((error) => (error ? reject(error) : resolve({ frame, kind: 'gray16' }))),
        ),
      close() {},
    }),
  });
  view.draw = (frame) => {
    drawn.push(frame.pts);
    view.shown = frame;
    view.drawnPalette = view.palette;
    view.drawnRotation = view.rotation(frame.thermalMetadata);
    canvas.hidden = false;
  };
  view.setSource({}, { frames });
  const settle = async (error) => {
    pending.shift()?.(error);
    for (let i = 0; i < 5; i++) await null;
  };
  return { view, pending, drawn, canvas, settle };
}
const at = (pts, epoch = 0) => ({ pts, epoch });

test('the inset shows the newest frame decoded, and none that a seek has left behind', async () => {
  const frames = [at(1), at(1.2), at(1.4)],
    { view, pending, drawn, canvas, settle } = inset(frames);
  view.update(at(1.05), 'White hot');
  // playback moves on while the first frame is decoding: it is still shown, then the next
  view.update(at(1.45), 'White hot');
  assert.equal(pending.length, 1, 'one decode at a time');
  await settle();
  assert.deepEqual(drawn, [1]);
  await settle();
  assert.deepEqual(drawn, [1, 1.4]);
  // the same frame again costs no decode
  view.update(at(1.5), 'White hot');
  assert.equal(pending.length, 0);
  // a seek back while a later frame would be on show: that picture goes at once
  view.update(at(1.25), 'White hot');
  assert.equal(canvas.hidden, true);
  // and a decode the seek overtook is not drawn
  view.update(at(1.05), 'White hot');
  await settle();
  assert.deepEqual(drawn, [1, 1.4]);
  await settle();
  assert.deepEqual(drawn, [1, 1.4, 1]);
  // before the first thermal frame, or in another run of the stream: nothing to show
  view.update(at(0.5), 'White hot');
  assert.equal(canvas.hidden, true);
  view.update(at(1.5, 1), 'White hot');
  assert.equal(canvas.hidden, true);
});

test('the inset marks a frame stale only after one second', async () => {
  const { view, canvas, settle } = inset([at(1), at(3)]);
  view.update(at(2), 'White hot');
  await settle();
  assert.equal(canvas.stale, false);
  view.update(at(2.01), 'White hot');
  assert.equal(canvas.stale, true);
  view.update(at(3), 'White hot');
  await settle();
  assert.equal(canvas.stale, false);
});

test('inset draw failures are reported on both decode and palette redraw', async () => {
  const { view, settle } = inset([at(1), at(2)]),
    errors = [];
  view.onError = (e) => errors.push(e.message);
  view.update(at(1), 'White hot');
  await settle();
  view.draw = () => {
    throw new Error('draw failed');
  };
  view.update(at(1), 'Black hot');
  assert.deepEqual(errors, ['draw failed']);
  view.update(at(2), 'Black hot');
  await settle();
  assert.deepEqual(errors, ['draw failed', 'draw failed']);
});

test('the inset works again after its source is changed during a decode', async () => {
  const frames = [at(1), at(1.2)],
    { view, pending, drawn, settle } = inset(frames);
  view.update(at(1.05), 'White hot');
  assert.equal(pending.length, 1);
  view.setSource(null, null);
  await settle();
  assert.deepEqual(drawn, [], 'a result for the old source is dropped');
  view.setSource({}, { frames });
  view.update(at(1.25), 'White hot');
  assert.equal(pending.length, 1);
  await settle();
  assert.deepEqual(drawn, [1.2]);
});

test('a thermal frame that will not decode is reported once, not for every video frame', async () => {
  const frames = [at(1), at(1.2)],
    { view, pending, drawn, settle } = inset(frames),
    errors = [];
  view.onError = (e) => errors.push(e.message);
  view.update(at(1.05), 'White hot');
  await settle(new Error('bad frame'));
  view.update(at(1.1), 'White hot');
  view.update(at(1.15), 'White hot');
  assert.equal(pending.length, 0);
  assert.deepEqual(errors, ['bad frame']);
  // the next thermal frame is tried as usual
  view.update(at(1.25), 'White hot');
  await settle();
  assert.deepEqual(drawn, [1.2]);
});

test('a single-track recording replayed with one SegmentUID is not taken for a mux replay', async () => {
  const { rec, clock } = recorder(),
    head = liveHead(),
    named = {
      ...head,
      info: muxHead(7).info,
    },
    pass = () => join(headBytes(named), liveCluster(1000, 0), liveCluster(1200, 1));
  rec.beginConnection();
  assert.equal((await rec.feed(pass())).frames.length, 2);
  clock.now += 5000;
  rec.beginConnection();
  // the same file again, as a looping publisher sends it: a new epoch, nothing dropped
  const again = await rec.feed(pass());
  assert.deepEqual(
    again.frames.map((f) => [f.id, f.epoch]),
    [
      [2, 1],
      [3, 1],
    ],
  );
});

test('a newer thermal frame is still tried after one fails to decode', async () => {
  const frames = [at(1), at(1.2)],
    { view, pending, drawn, settle } = inset(frames);
  view.onError = () => {};
  view.update(at(1.05), 'White hot');
  view.update(at(1.25), 'White hot');
  await settle(new Error('bad frame'));
  assert.equal(pending.length, 1, 'the frame asked for meanwhile is decoded');
  await settle();
  assert.deepEqual(drawn, [1.2]);
});

test('the inset keeps the picture it drew, unrotated, for the map and says when it changes', async () => {
  const context = new Proxy({}, { get: () => () => {} }),
    globals = { OffscreenCanvas: globalThis.OffscreenCanvas, ImageData: globalThis.ImageData };
  globalThis.OffscreenCanvas = class {
    constructor(width, height) {
      Object.assign(this, { width, height });
    }
    getContext() {
      return context;
    }
  };
  globalThis.ImageData = class {};
  try {
    let draws = 0;
    const canvas = { hidden: true, classList: { toggle() {} }, getContext: () => context },
      decoded = { kind: 'gray16', data: new Uint16Array(6).fill(100), width: 3, height: 2 },
      view = new InsetView(canvas, {
        onDraw: () => draws++,
        decoderFor: () => ({ decode: async () => decoded, close() {} }),
      });
    view.setSource({}, { frames: [at(1), at(2)] });
    view.update(at(1.5), 'White hot');
    for (let i = 0; i < 5; i++) await null;
    assert.equal(draws, 1);
    assert.equal(view.shown.pts, 1);
    assert.deepEqual([view.image.width, view.image.height], [3, 2]);
    // a seek back to before the frame: its picture is not one to project
    view.update(at(0.5), 'White hot');
    assert.equal(view.image, null);
    assert.equal(view.decoded, null);
    assert.equal(draws, 2, 'the map is told the picture has gone');
    view.setSource(null, null);
    assert.equal(view.image, null);
  } finally {
    Object.assign(globalThis, globals);
  }
});
