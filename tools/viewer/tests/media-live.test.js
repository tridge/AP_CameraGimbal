import test from 'node:test';
import { crc32 } from 'node:zlib';
import assert from 'node:assert/strict';
import { openMedia } from '../src/media/containers.js';
import {
  LiveError,
  LiveRecorder,
  MatroskaLiveDemuxer,
  clusterTicks,
  retimeCluster,
} from '../src/media/matroska-live.js';
import { LiveStore, StoreFullError } from '../src/media/live-store.js';
import { parseLiveUrl, liveName } from '../src/media/live-source.js';
import { headBytes, join, liveCluster, liveHead, eb } from './helpers/live-stream.js';

const stream = (ticks) => join(headBytes(), ...ticks.map((t, i) => liveCluster(t, i)));

async function indexFile(bytes) {
  const source = await openMedia(new Blob([bytes]));
  for await (const batch of source.index()) void batch;
  return source;
}
function recorder(options = {}) {
  const clock = { now: 1e6 };
  const store = new LiveStore({ segmentBytes: 256, ...options });
  return { store, clock, rec: new LiveRecorder({ store, now: () => clock.now }) };
}
async function saved(store) {
  const { parts } = await store.snapshot();
  return new Uint8Array(await new Blob(parts).arrayBuffer());
}

test('demuxer frames the prefix and clusters at every chunk split', () => {
  const bytes = stream([1000, 1200, 1400]);
  for (let split = 1; split < bytes.length; split++) {
    const demuxer = new MatroskaLiveDemuxer(),
      items = [...demuxer.push(bytes.slice(0, split)), ...demuxer.push(bytes.slice(split))];
    assert.deepEqual(
      items.map((i) => i.type),
      ['head', 'cluster', 'cluster', 'cluster'],
    );
    assert.deepEqual(items[2].bytes, liveCluster(1200, 1));
  }
  const demuxer = new MatroskaLiveDemuxer(),
    types = [];
  for (const byte of bytes) types.push(...demuxer.push(Uint8Array.of(byte)).map((i) => i.type));
  assert.equal(types.length, 4);
});

test('demuxer rejects MPEG-TS, a known-size Segment and oversized elements', () => {
  assert.throws(
    () => new MatroskaLiveDemuxer().push(Uint8Array.of(0x47, 0x40, 0, 0x10)),
    (e) => e instanceof LiveError && e.code === 'mpegts' && e.terminal,
  );
  const head = liveHead();
  assert.throws(
    () => new MatroskaLiveDemuxer().push(join(head.ebml, eb('18538067', head.info))),
    /unknown-size/,
  );
  const big = join(headBytes(), Uint8Array.of(0x1f, 0x43, 0xb6, 0x75, 0x10, 0x40, 0x00, 0x01));
  assert.throws(() => new MatroskaLiveDemuxer().push(big), /Oversized/);
  assert.throws(
    () => new MatroskaLiveDemuxer().push(join(headBytes(), eb('1549a966', new Uint8Array(2)))),
    /Unexpected/,
  );
});

test('a recorded live stream indexes as the same file would, without the source Duration', async () => {
  const { rec, store } = recorder(),
    bytes = stream([1000, 1200, 1400, 1600]),
    frames = [];
  rec.beginConnection();
  for (let at = 0; at < bytes.length; at += 37)
    frames.push(...(await rec.feed(bytes.slice(at, at + 37))).frames);
  const file = await saved(store),
    source = await indexFile(file);
  assert.equal(frames.length, 4);
  assert.deepEqual(
    frames.map((f) => f.id),
    [0, 1, 2, 3],
  );
  for (const [i, frame] of frames.entries()) {
    const other = source.frames[i];
    for (const key of ['pts', 'offset', 'size', 'keyframe', 'duration', 'timestampTicks'])
      assert.equal(frame[key], other[key], key);
    assert.deepEqual(frame.extents, other.extents);
    assert.deepEqual(frame.telemetry, other.telemetry);
    assert.deepEqual(frame.thermalMetadata, other.thermalMetadata);
    assert.deepEqual(await store.read(frame.offset, frame.size), await source.readPacket(other));
  }
  // 0x4489 Duration is gone; everything else of the prefix is the publisher's
  assert.equal(file.length, bytes.length - 11);
  assert.ok(store.segments.length > 1);
});

test('a reconnect to the same publisher drops the repeated join cluster and keeps the gap', async () => {
  const { rec, clock } = recorder();
  rec.beginConnection();
  const first = (await rec.feed(stream([1000, 1200]))).frames;
  // half a cluster is lost with the connection
  await rec.feed(liveCluster(1400, 2).slice(0, 20));
  clock.now += 3000;
  rec.beginConnection();
  const again = await rec.feed(join(headBytes(), liveCluster(1200, 1), liveCluster(4200, 3)));
  assert.equal(again.tracks, undefined);
  assert.equal(first.length, 2);
  assert.deepEqual(
    again.frames.map((f) => [f.id, f.epoch, f.pts]),
    [[2, 0, 4.2]],
  );
});

test('a restarted publisher starts a new epoch after the frames held, retimed in the stored bytes', async () => {
  const { rec, store, clock } = recorder();
  rec.beginConnection();
  await rec.feed(stream([250, 450]));
  clock.now += 2000;
  rec.beginConnection();
  const next = (await rec.feed(stream([0, 200]))).frames;
  assert.deepEqual(
    next.map((f) => [f.id, f.epoch, f.timestampTicks, f.sourceTimestampTicks]),
    [
      [2, 1, 2450, 0],
      [3, 1, 2650, 200],
    ],
  );
  // a later timestamp that our clock cannot account for is also a new publisher
  clock.now += 1000;
  rec.beginConnection();
  const later = (await rec.feed(join(headBytes(), liveCluster(900000, 9)))).frames;
  assert.deepEqual([later[0].epoch, later[0].timestampTicks], [2, 3650]);
  const source = await indexFile(await saved(store));
  assert.deepEqual(
    source.frames.map((f) => f.timestampTicks),
    [250, 450, 2450, 2650, 3650],
  );
  for (const frame of [...next, ...later]) {
    const other = source.frames[frame.id];
    assert.deepEqual(frame.extents, other.extents);
    assert.deepEqual(frame.telemetry, other.telemetry);
    assert.deepEqual(await store.read(frame.offset, frame.size), await source.readPacket(other));
  }
});

test('a changed TrackUID keeps an identical first Cluster in the new epoch', async () => {
  const { rec } = recorder(),
    first = liveCluster(200);
  rec.beginConnection();
  await rec.feed(join(headBytes(), first));
  rec.beginConnection();
  const again = await rec.feed(
    join(headBytes(liveHead({ trackUid: 2 })), first, liveCluster(400, 1)),
  );
  assert.deepEqual(
    again.frames.map((f) => [f.id, f.epoch, f.sourceTimestampTicks]),
    [
      [1, 1, 200],
      [2, 1, 400],
    ],
  );
});

test('retiming grows the timestamp and size fields and leaves the block bytes alone', () => {
  // 126 bytes of content: two more for the timestamp take the size field to two bytes
  const block = eb('a3', new Uint8Array(121).fill(9)),
    cluster = eb('1f43b675', join(eb('e7', Uint8Array.of(255)), block)),
    out = retimeCluster(cluster, 70000);
  assert.equal(cluster.length, 5 + 126);
  assert.equal(clusterTicks(out), 70000);
  assert.equal(out.length, cluster.length + 2 + 1);
  assert.deepEqual(out.slice(-block.length), block);
});

test('changed TrackUID, checksums and Void padding allow a reconnect', async () => {
  const { rec } = recorder();
  function checked(id, content) {
    const checksum = Buffer.alloc(4);
    checksum.writeUInt32LE(crc32(content));
    return eb(id, join(eb('bf', checksum), content));
  }
  for (const trackUid of [1, 2]) {
    const head = liveHead({ trackUid });
    // The fixture has a five-byte Tracks header and a two-byte TrackEntry header.
    const padding = eb('ec', new Uint8Array(trackUid));
    head.tracks = checked(
      '1654ae6b',
      join(padding, checked('ae', join(head.tracks.subarray(7), padding))),
    );
    rec.beginConnection();
    const batch = await rec.feed(join(headBytes(head), liveCluster(trackUid * 200)));
    assert.equal(batch.frames.length, 1);
  }
});

test('video-only Matroska explains the required thermal track', async () => {
  const { rec } = recorder();
  const head = liveHead({ codec: 'V_MPEG4/ISO/AVC' });
  rec.beginConnection();
  await assert.rejects(
    rec.feed(headBytes(head)),
    (e) =>
      e.code === 'codec' && e.terminal && /require a raw thermal \(FFV1\) track/.test(e.message),
  );
});

test('changed tracks end the session', async () => {
  const { rec } = recorder();
  rec.beginConnection();
  await rec.feed(stream([0]));
  rec.beginConnection();
  await assert.rejects(
    rec.feed(headBytes(liveHead({ width: 320 }))),
    (e) => e.code === 'tracks' && e.terminal,
  );
});

test('store reads across segments and the tail, and stops when memory is exhausted', async () => {
  const written = [],
    store = new LiveStore({
      segmentBytes: 10,
      writeSegment: async (index, bytes) => {
        written.push(index);
        return new Blob([bytes]);
      },
    }),
    all = Uint8Array.from({ length: 37 }, (_, i) => i);
  for (let at = 0; at < all.length; at += 7)
    assert.equal(await store.append(all.slice(at, at + 7)), at);
  await store.sealing;
  assert.deepEqual(written, [0, 1]);
  assert.deepEqual(await store.read(0, 37), all);
  assert.deepEqual(await store.read(12, 20), all.slice(12, 32));
  assert.deepEqual(await store.read(30, 7), all.slice(30));
  await assert.rejects(store.read(30, 8), /past the end/);
  assert.equal(store.memory, 9);

  const small = new LiveStore({ segmentBytes: 8, memoryLimit: 20 });
  await small.append(new Uint8Array(12));
  await assert.rejects(small.append(new Uint8Array(12)), StoreFullError);
  assert.equal((await small.snapshot()).size, 12);
});

test('a failed segment write keeps the received bytes and stops the recording', async () => {
  const store = new LiveStore({
    segmentBytes: 4,
    writeSegment: async () => {
      throw new DOMException('full', 'QuotaExceededError');
    },
  });
  await store.append(Uint8Array.of(1, 2, 3, 4, 5));
  await assert.rejects(store.append(Uint8Array.of(6)), /storage is full/);
  assert.deepEqual(await store.read(1, 3), Uint8Array.of(2, 3, 4));
  assert.equal((await store.snapshot()).size, 5);
});

test('a cluster that does not parse is not stored, and earlier frames of the message are kept', async () => {
  const { rec, store } = recorder(),
    // a BlockGroup whose block has a laced flag
    bad = eb(
      '1f43b675',
      join(eb('e7', Uint8Array.of(9)), eb('a3', Uint8Array.of(0x81, 0, 0, 2, 1))),
    ),
    out = { frames: [] };
  rec.beginConnection();
  await rec.feed(stream([1000]));
  const size = store.size;
  await assert.rejects(rec.feed(join(liveCluster(1200, 1), bad), out), /Laced/);
  assert.equal(out.frames.length, 1);
  assert.equal(store.size, size + liveCluster(1200, 1).length);
  rec.beginConnection();
  await rec.feed(join(headBytes(), liveCluster(1400, 2)));
  const source = await indexFile(await saved(store));
  assert.deepEqual(
    source.frames.map((f) => f.timestampTicks),
    [1000, 1200, 1400],
  );
});

test('a repeated join cluster does not hide a publisher restart behind it', async () => {
  const { rec, clock } = recorder();
  rec.beginConnection();
  await rec.feed(stream([100]));
  clock.now += 60000;
  rec.beginConnection();
  const next = (await rec.feed(join(headBytes(), liveCluster(100, 0), liveCluster(200, 1)))).frames;
  assert.deepEqual(
    next.map((f) => [f.epoch, f.timestampTicks]),
    [[1, 60100]],
  );
});

test('a large cluster arriving in relay-sized messages is joined once', () => {
  const big = liveCluster(5, 0, { payload: new Uint8Array(3000000).fill(7) }),
    bytes = join(headBytes(), big, liveCluster(6, 1)),
    demuxer = new MatroskaLiveDemuxer(),
    items = [];
  let joins = 0;
  for (let at = 0; at < bytes.length; at += 16384) {
    const before = demuxer.chunks.length;
    items.push(...demuxer.push(bytes.slice(at, at + 16384)));
    if (demuxer.chunks.length <= 1 && before > 1) joins++;
  }
  assert.deepEqual(
    items.map((i) => i.type),
    ['head', 'cluster', 'cluster'],
  );
  assert.deepEqual(items[1].bytes, big);
  assert.ok(joins <= 3, `joined ${joins} times`);
});

test('a short segment write is never used for the saved recording', async () => {
  const store = new LiveStore({
    segmentBytes: 4,
    writeSegment: async (index, bytes) => new Blob([bytes.subarray(0, 2)]),
  });
  await store.append(Uint8Array.of(1, 2, 3, 4));
  await assert.rejects(store.append(Uint8Array.of(5)), /storage failed/);
  assert.deepEqual(await saved(store), Uint8Array.of(1, 2, 3, 4));
});

test('without file storage sealed segments are Blobs and count against the memory limit', async () => {
  const store = new LiveStore({ segmentBytes: 4, memoryLimit: 10 });
  await store.append(Uint8Array.of(1, 2, 3, 4));
  await store.append(Uint8Array.of(5, 6, 7, 8));
  await store.sealing;
  assert.ok(store.segments.every((s) => s.blob instanceof Blob && !s.bytes));
  assert.deepEqual(await store.read(2, 4), Uint8Array.of(3, 4, 5, 6));
  await assert.rejects(store.append(Uint8Array.of(9, 9, 9)), StoreFullError);
});

test('live addresses: wss only from https, and never a password in the address', () => {
  const https = 'https://plot.example/video/';
  assert.equal(
    parseLiveUrl(' wss://proxy.example:40003 ', https).url.href,
    'wss://proxy.example:40003/',
  );
  assert.equal(parseLiveUrl('https://proxy.example:40003/x', https).url.protocol, 'wss:');
  assert.equal(parseLiveUrl('ws://127.0.0.1:9/', 'http://127.0.0.1/').url.protocol, 'ws:');
  assert.throws(() => parseLiveUrl('ws://proxy.example:40003/', https), /wss:\/\//);
  for (const bad of [
    'wss://h:1/?pw=secret',
    'wss://user:secret@h:1/',
    'wss://h:1/?t=secret',
    'secret',
  ])
    assert.throws(
      () => parseLiveUrl(bad, https),
      (e) => !e.message.includes('secret'),
    );
  assert.equal(
    liveName(new URL('wss://proxy.example:40003/'), Date.UTC(2026, 10, 26, 1, 2, 3)),
    'live-proxy.example-40003-20261126T010203Z.mkv',
  );
});

// ---- live MPEG-TS video ----
const tsHelpers = await import('./helpers/ts-stream.js');
const { TsLiveRecorder, retimePacket } = await import('../src/media/mpegts-live.js');
const { transportPayload } = await import('../src/media/containers.js');
const TICKS = 9000; // 10 fps

function tsRecorder() {
  const clock = { now: 1e6 };
  const store = new LiveStore({ segmentBytes: 4096 });
  return { store, clock, rec: new TsLiveRecorder({ store, now: () => clock.now }) };
}
// frames [from, to) at their own times, as one connection delivers them after the tables
function tsRun(from, to, { start = 0, counter = { value: 0 } } = {}) {
  const parts = [tsHelpers.tsTables()];
  for (let n = from; n < to; n++)
    parts.push(tsHelpers.tsFrame(n, start + (n - from) * TICKS, counter));
  return tsHelpers.join(...parts);
}
async function feedAll(rec, bytes, clock, step = 1000) {
  const out = { frames: [] };
  for (let at = 0; at < bytes.length; at += step) {
    await rec.feed(bytes.slice(at, at + step), out);
    if (clock) clock.now += 20;
  }
  return out;
}

test('live MPEG-TS: frames are indexed whatever the chunking, and the stored stream reopens', async () => {
  const bytes = tsRun(0, 12);
  let reference = null;
  for (const step of [1, 7, 188, 189, 1000, bytes.length]) {
    const { rec, store } = tsRecorder(),
      out = await feedAll(rec, bytes, null, step);
    // the last access unit is unfinished and the two before it wait, as in a file
    assert.equal(out.frames.length, 9, `step ${step}`);
    assert.deepEqual(
      out.frames.map((f) => f.id),
      [...Array(9).keys()],
    );
    assert.equal(out.tracks[0].codec, 'avc');
    assert.ok(out.frames.every((f, i) => Math.abs(f.pts - i * 0.1) < 1e-9 && f.decodable));
    assert.deepEqual(
      out.frames.map((f) => f.keyframe),
      [...Array(9).keys()].map((i) => i % 5 === 0),
    );
    const stored = await saved(store);
    reference ??= stored;
    assert.deepEqual(stored, reference);
    // the coded bytes of a frame come back from its packet span
    const f = out.frames[6],
      span = stored.subarray(f.transport.packetStart, f.transport.packetEnd);
    assert.deepEqual(transportPayload(span, f.transport.packetStart, f), tsHelpers.accessUnit(6));
  }
  const reopened = await indexFile(reference);
  assert.equal(reopened.frames.length, 12);
  assert.equal(reopened.warnings.length, 0);
});

test('live MPEG-TS: a rejoin at a keyframe already held repeats nothing and keeps the group decodable', async () => {
  const { rec, store, clock } = tsRecorder(),
    counter = { value: 0 };
  // frames 0..8, the connection ends part way through frame 8
  const first = tsRun(0, 9, { counter }),
    out = await feedAll(rec, first.subarray(0, first.length - 188), clock);
  clock.now += 300;
  rec.beginConnection();
  // the relay starts the viewer again at keyframe 5 and carries on to frame 14
  const again = tsHelpers.join(
    tsHelpers.tsTables(),
    ...[...Array(10).keys()].map((i) => tsHelpers.tsFrame(5 + i, (5 + i) * TICKS, counter)),
  );
  await feedAll(rec, again, clock, 500);
  await rec.feed(new Uint8Array(0), out);
  const all = [...out.frames];
  for (const f of (await feedAll(rec, tsHelpers.tsFrame(15, 15 * TICKS, counter), clock)).frames)
    all.push(f);
  void store;
  const { rec: whole } = tsRecorder(),
    expected = await feedAll(whole, tsRun(0, 16), null);
  // no frame twice, none missing, one epoch
  assert.equal(rec.epoch, 0);
  assert.equal(rec.frames, expected.frames.length);
  const reopened = await indexFile(await saved(store));
  assert.deepEqual(
    reopened.frames.map((f) => Math.round(f.pts * 10)),
    [...Array(16).keys()],
  );
});

test('live MPEG-TS: a publisher that restarts its clock continues the timeline in a new epoch', async () => {
  const { rec, store, clock } = tsRecorder(),
    out = await feedAll(rec, tsRun(0, 10), clock);
  clock.now += 2500;
  rec.beginConnection();
  // a restarted camera: its clock starts again
  const later = await feedAll(rec, tsRun(0, 10, { start: 4500 }), clock);
  assert.equal(rec.epoch >= 1, true);
  const reopened = await indexFile(await saved(store));
  const pts = reopened.frames.map((f) => f.pts);
  assert.ok(
    pts.every((t, i) => i === 0 || t > pts[i - 1]),
    'stored timestamps keep increasing',
  );
  // the gap is about the time the stream was away, not the publisher's clock
  const gap = Math.max(...pts.slice(1).map((t, i) => t - pts[i]));
  assert.ok(gap > 2 && gap < 4, `gap ${gap}`);
  // frames held when the stream went away keep their state; the new epoch starts at a keyframe
  assert.ok(out.frames.every((f) => f.decodable));
  assert.deepEqual(
    later.frames.map((f) => [f.epoch, f.decodable]),
    [...Array(2).fill([0, true]), ...Array(later.frames.length - 2).fill([1, true])],
  );
});

test('live MPEG-TS: retimePacket moves PES timestamps; a Matroska stream on this recorder is terminal', async () => {
  const counter = { value: 0 },
    packets = tsHelpers.tsFrame(0, 1000, counter);
  retimePacket(packets.subarray(0, 188), 9000);
  const { rec } = tsRecorder(),
    out = await feedAll(
      rec,
      tsHelpers.join(
        tsHelpers.tsTables(),
        packets,
        tsHelpers.tsFrame(1, 19000, counter),
        tsHelpers.tsFrame(2, 28000, counter),
        tsHelpers.tsFrame(3, 37000, counter),
      ),
      null,
    );
  assert.equal(Math.round(out.frames[0].pts * 90000), 10000);
  await assert.rejects(
    () => new TsLiveRecorder({ store: new LiveStore({}) }).feed(headBytes()),
    (e) => e instanceof LiveError && e.terminal,
  );
});

const frameTimes = (frames) => frames.map((f) => Math.round(f.pts * 10));

test('live MPEG-TS: a rejoin at the access unit that was cut off is not a restart', async () => {
  const { rec, store, clock } = tsRecorder(),
    counter = { value: 0 };
  // frames 0..10; the connection ends part way through keyframe 10
  const first = tsRun(0, 11, { counter });
  await feedAll(rec, first.subarray(0, first.length - 188), clock);
  for (let again = 0; again < 2; again++) {
    clock.now += 4000;
    rec.beginConnection();
    // the relay starts at keyframe 10 each time; the second connection is cut in it too
    const next = tsHelpers.join(
      tsHelpers.tsTables(),
      ...[...Array(again ? 6 : 1).keys()].map((i) =>
        tsHelpers.tsFrame(10 + i, (10 + i) * TICKS, counter),
      ),
    );
    await feedAll(rec, again ? next : next.subarray(0, next.length - 188), clock);
  }
  const out = { frames: [] };
  rec.finish(out);
  assert.equal(rec.epoch, 0);
  // every frame once, at its own time; the last was still arriving when the stream ended
  assert.deepEqual(frameTimes((await indexFile(await saved(store))).frames), [...Array(16).keys()]);
  assert.equal(rec.frames, 15);
});

test('live MPEG-TS: a signalled video discontinuity waits for a keyframe', async () => {
  const { rec, clock } = tsRecorder(),
    counter = { value: 0 },
    signal = new Uint8Array(188).fill(255);
  signal.set([0x47, tsHelpers.VIDEO_PID >> 8, tsHelpers.VIDEO_PID & 255, 0x20, 183, 0x80]);
  // no packet is missing by the counters, and frame 6 is lost
  const out = await feedAll(
    rec,
    tsHelpers.join(tsRun(0, 7, { counter }), signal, tsRun(7, 13, { start: 7 * TICKS, counter })),
    clock,
  );
  rec.finish(out);
  assert.deepEqual(frameTimes(out.frames), [0, 1, 2, 3, 4, 5, 7, 8, 9, 10, 11]);
  assert.deepEqual(
    out.frames.map((f) => f.decodable),
    [true, true, true, true, true, true, false, false, false, true, true],
  );
});

const tsLater = (counter, from, to, options) =>
  [...Array(to - from).keys()].map((i) =>
    tsHelpers.tsFrame(from + i, (from + i) * TICKS, counter, options),
  );

test('live MPEG-TS: a restarted publisher cut off in its first access unit loses nothing on rejoin', async () => {
  const { rec, clock } = tsRecorder();
  await feedAll(rec, tsRun(0, 20), clock);
  const out = { frames: [] };
  for (const whole of [false, true]) {
    clock.now += 3000;
    rec.beginConnection();
    // a zero-based clock again; the first of these connections ends in its first keyframe
    const counter = { value: 0 },
      first = tsHelpers.tsFrame(100, 0, counter, { bytes: 500 }),
      rest = [...Array(12).keys()].map((i) => tsHelpers.tsFrame(101 + i, (1 + i) * TICKS, counter));
    const part = await feedAll(
      rec,
      whole
        ? tsHelpers.join(tsHelpers.tsTables(), first, ...rest)
        : tsHelpers.join(tsHelpers.tsTables(), first.subarray(0, 3 * 188)),
      clock,
    );
    out.frames.push(...part.frames);
  }
  rec.finish(out);
  assert.equal(rec.epoch, 1);
  assert.equal(out.frames.filter((f) => f.epoch === 1).length, 12);
  assert.ok(out.frames.filter((f) => f.epoch === 1).every((f) => f.decodable));
});

test('live MPEG-TS: lost packets among those of frames already held do not cut the frames that follow', async () => {
  const { rec, clock } = tsRecorder(),
    counter = { value: 0 },
    first = tsRun(0, 9, { counter }),
    out = await feedAll(rec, first.subarray(0, first.length - 188), clock);
  clock.now += 300;
  rec.beginConnection();
  // the relay starts at keyframe 5; the counter jumps before frame 6, which is held
  const again = { value: 0 },
    five = tsHelpers.tsFrame(5, 5 * TICKS, again);
  again.value += 5;
  out.frames.push(
    ...(
      await feedAll(
        rec,
        tsHelpers.join(tsHelpers.tsTables(), five, ...tsLater(again, 6, 13)),
        clock,
      )
    ).frames,
  );
  rec.finish(out);
  assert.deepEqual(frameTimes(out.frames), [...Array(12).keys()]);
  assert.ok(out.frames.every((f) => f.decodable));
});

test('live MPEG-TS: a rejoin that lost the start of the first access unit not held waits for a keyframe', async () => {
  const { rec, clock } = tsRecorder(),
    counter = { value: 0 },
    first = tsRun(0, 9, { counter }),
    out = await feedAll(rec, first.subarray(0, first.length - 188), clock);
  clock.now += 300;
  rec.beginConnection();
  // the relay starts at keyframe 5; the first packet of frame 8 does not arrive
  const again = { value: 0 },
    units = tsLater(again, 5, 13);
  units[3] = units[3].subarray(188);
  out.frames.push(
    ...(await feedAll(rec, tsHelpers.join(tsHelpers.tsTables(), ...units), clock)).frames,
  );
  rec.finish(out);
  assert.deepEqual(frameTimes(out.frames), [0, 1, 2, 3, 4, 5, 6, 7, 9, 10, 11]);
  assert.deepEqual(
    out.frames.map((f) => f.decodable),
    [...Array(8).fill(true), false, true, true],
  );
});

test('live MPEG-TS: a discontinuity signalled before frames already held does not cut the frames that follow', async () => {
  const { rec, clock } = tsRecorder(),
    counter = { value: 0 },
    first = tsRun(0, 7, { counter }),
    out = await feedAll(rec, first.subarray(0, first.length - 188), clock),
    signal = new Uint8Array(188).fill(255);
  signal.set([0x47, tsHelpers.VIDEO_PID >> 8, tsHelpers.VIDEO_PID & 255, 0x20, 183, 0x80]);
  clock.now += 300;
  rec.beginConnection();
  // the relay starts at keyframe 5
  const again = { value: 0 };
  out.frames.push(
    ...(
      await feedAll(
        rec,
        tsHelpers.join(tsHelpers.tsTables(), signal, ...tsLater(again, 5, 11)),
        clock,
      )
    ).frames,
  );
  rec.finish(out);
  assert.deepEqual(frameTimes(out.frames), [...Array(10).keys()]);
  assert.ok(out.frames.every((f) => f.decodable));
});

test('live MPEG-TS: a restarted publisher whose times repeat those held is a new epoch', async () => {
  const { rec, store, clock } = tsRecorder(),
    first = await feedAll(rec, tsRun(0, 10), clock);
  clock.now += 3000;
  rec.beginConnection();
  // a zero-based clock again, joined at its keyframe 5: a time that is held, other pictures
  const counter = { value: 0 },
    later = await feedAll(
      rec,
      tsHelpers.join(
        tsHelpers.tsTables(),
        ...[...Array(10).keys()].map((i) =>
          tsHelpers.tsFrame(105 + i, (5 + i) * TICKS, counter, { bytes: 310 }),
        ),
      ),
      clock,
    );
  rec.finish(later);
  assert.equal(rec.epoch, 1);
  // none of the new publisher's frames is taken for one already held; the last frame of
  // the old one was still open when it went away
  assert.equal(first.frames.length, 7);
  assert.deepEqual(
    later.frames.map((f) => f.epoch),
    [0, 0, ...Array(9).fill(1)],
  );
  const pts = (await indexFile(await saved(store))).frames.map((f) => f.pts);
  assert.equal(pts.length, 19);
  assert.ok(pts.every((t, i) => i === 0 || t > pts[i - 1]));
});

test('live MPEG-TS: a codec change on the same stream ends the session', async () => {
  const { rec, clock } = tsRecorder();
  await feedAll(rec, tsRun(0, 10), clock);
  rec.beginConnection();
  await assert.rejects(
    () => rec.feed(tsHelpers.join(tsHelpers.tsTables({ type: 0x24 }), tsRun(0, 3).subarray(376))),
    (e) => e instanceof LiveError && e.code === 'tracks' && e.terminal,
  );
});

test('live MPEG-TS: ending the stream indexes the frames still held, but not the one arriving', async () => {
  const { rec, store } = tsRecorder(),
    out = await feedAll(rec, tsRun(0, 12), null);
  assert.equal(out.frames.length, 9);
  rec.finish(out);
  assert.deepEqual(
    out.frames.map((f) => f.id),
    [...Array(11).keys()],
  );
  // nothing says the last access unit is complete: a file reader has to take it as it is
  assert.deepEqual(
    frameTimes(out.frames),
    frameTimes((await indexFile(await saved(store))).frames).slice(0, -1),
  );
  // a stream of three frames can be saved
  const short = tsRecorder(),
    few = await feedAll(short.rec, tsRun(0, 3), null);
  assert.equal(few.frames.length, 0);
  short.rec.finish(few);
  assert.equal(few.frames.length, 2);
  assert.ok(few.tracks[0].width);
});

test('live MPEG-TS: junk longer than a few packets is skipped without a reconnect', async () => {
  const { rec, store, clock } = tsRecorder(),
    counter = { value: 0 },
    out = await feedAll(rec, tsRun(0, 10, { counter }), clock);
  await feedAll(rec, new Uint8Array(188 * 10 + 31).fill(0x55), clock, 300);
  const rest = tsHelpers.join(
    ...[...Array(80).keys()].map((i) => tsHelpers.tsFrame(10 + i, (10 + i) * TICKS, counter)),
  );
  for (const f of (await feedAll(rec, rest, clock)).frames) out.frames.push(f);
  rec.finish(out);
  assert.equal(rec.epoch, 0);
  // frame 9 was still open when the junk came: it is not a frame, here or in the saved file
  assert.deepEqual(
    frameTimes(out.frames),
    [...Array(89).keys()].filter((n) => n !== 9),
  );
  assert.deepEqual(
    frameTimes((await indexFile(await saved(store))).frames),
    [...Array(90).keys()].filter((n) => n !== 9),
  );
  assert.equal(store.size % 188, 0);
});

test('live MPEG-TS: what a failed message stored is indexed, and nothing else', async () => {
  const { rec, store, clock } = tsRecorder(),
    counter = { value: 0 },
    good = tsRun(0, 12, { counter }),
    out = { frames: [] };
  // one message: twelve frames, then more junk than is tolerated
  await assert.rejects(
    () => rec.feed(tsHelpers.join(good, new Uint8Array(188 * 80).fill(0x55)), out),
    (e) => e instanceof LiveError && e.code === 'format' && !e.terminal,
  );
  assert.equal(store.size, good.length);
  assert.equal(out.frames.length, 9);
  rec.beginConnection();
  clock.now += 500;
  const next = tsHelpers.join(
    tsHelpers.tsTables(),
    ...[...Array(8).keys()].map((i) => tsHelpers.tsFrame(10 + i, (10 + i) * TICKS, counter)),
  );
  for (const f of (await feedAll(rec, next, clock)).frames) out.frames.push(f);
  rec.finish(out);
  assert.deepEqual(frameTimes(out.frames), [...Array(17).keys()]);
  assert.ok(out.frames.every((f) => f.transport.packetEnd <= store.size));
});

test('live MPEG-TS: a repeated packet that starts an access unit is not a restart', async () => {
  const { rec, clock } = tsRecorder(),
    counter = { value: 0 },
    parts = [tsHelpers.tsTables()];
  for (let n = 0; n < 12; n++) {
    const frame = tsHelpers.tsFrame(n, n * TICKS, counter);
    parts.push(n === 6 ? tsHelpers.join(frame.subarray(0, 188), frame) : frame);
  }
  const out = await feedAll(rec, tsHelpers.join(...parts), clock);
  rec.finish(out);
  assert.equal(rec.epoch, 0);
  assert.deepEqual(frameTimes(out.frames), [...Array(11).keys()]);
  assert.ok(out.frames.every((f) => f.decodable));
});

// transport packets of one frame
const tsPackets = (n) => tsHelpers.tsFrame(n, 0, { value: 0 }).length / 188;

test('live MPEG-TS: a restart that repeats a held time and first packet is still a new epoch', async () => {
  const { rec, store, clock } = tsRecorder(),
    first = await feedAll(rec, tsRun(0, 10), clock);
  clock.now += 3000;
  rec.beginConnection();
  // access unit 1285 starts as unit 5 does, and is longer
  const counter = { value: 0 },
    unit = (n, at, options) => tsHelpers.tsFrame(n, at * TICKS, counter, options),
    held = tsHelpers.tsFrame(5, 5 * TICKS, { value: 0 }),
    restart = unit(1285, 5, { bytes: 310 });
  assert.deepEqual(restart.subarray(4, 188), held.subarray(4, 188));
  const later = await feedAll(
    rec,
    tsHelpers.join(
      tsHelpers.tsTables(),
      restart,
      ...[...Array(9).keys()].map((i) => unit(106 + i, 6 + i, { bytes: 310 })),
    ),
    clock,
  );
  rec.finish(later);
  assert.equal(rec.epoch, 1);
  assert.equal(first.frames.length, 7);
  // all of the new publisher's frames but the one still arriving
  assert.deepEqual(
    later.frames.map((f) => f.epoch),
    [0, 0, ...Array(9).fill(1)],
  );
  assert.ok(later.frames.at(-9).keyframe && later.frames.at(-9).decodable);
  const pts = (await indexFile(await saved(store))).frames.map((f) => f.pts);
  assert.equal(pts.length, 19);
  assert.ok(pts.every((t, i) => i === 0 || t > pts[i - 1]));
});

test('live MPEG-TS: a second cut in the access unit that follows the frames held loses nothing', async () => {
  const { rec, store, clock } = tsRecorder(),
    counter = { value: 0 },
    first = tsRun(0, 9, { counter }),
    out = await feedAll(rec, first.subarray(0, first.length - 188), clock);
  // twice more the relay starts at keyframe 5; the first of them is cut in frame 8 too
  for (const last of [8, 15]) {
    clock.now += 300;
    rec.beginConnection();
    const next = tsHelpers.join(
      tsHelpers.tsTables(),
      ...[...Array(last - 4).keys()].map((i) => tsHelpers.tsFrame(5 + i, (5 + i) * TICKS, counter)),
    );
    const part = await feedAll(rec, last === 8 ? next.subarray(0, next.length - 188) : next, clock);
    out.frames.push(...part.frames);
  }
  rec.finish(out);
  assert.equal(rec.epoch, 0);
  assert.deepEqual(frameTimes(out.frames), [...Array(15).keys()]);
  assert.ok(out.frames.every((f) => f.decodable));
  assert.deepEqual(frameTimes((await indexFile(await saved(store))).frames), [...Array(16).keys()]);
});

test('live MPEG-TS: a saved recording does not join a cut-off access unit to the next connection', async () => {
  const { rec, store, clock } = tsRecorder(),
    counter = { value: 0 },
    first = tsRun(0, 8, { counter }),
    cut = counter.value, // continuity counter of the packet frame 8 is cut off after
    out = await feedAll(
      rec,
      tsHelpers.join(first, tsHelpers.tsFrame(8, 8 * TICKS, counter).subarray(0, 188)),
      clock,
    );
  clock.now += 300;
  rec.beginConnection();
  // the relay starts at keyframe 5, and frame 8 arrives with the next counter value
  counter.value = cut + 1 - tsPackets(5) - tsPackets(6) - tsPackets(7);
  const again = tsHelpers.join(
    tsHelpers.tsTables(),
    ...[...Array(8).keys()].map((i) => tsHelpers.tsFrame(5 + i, (5 + i) * TICKS, counter)),
  );
  out.frames.push(...(await feedAll(rec, again, clock)).frames);
  rec.finish(out);
  assert.deepEqual(frameTimes(out.frames), [...Array(12).keys()]);
  const reopened = await indexFile(await saved(store));
  assert.deepEqual(frameTimes(reopened.frames), [...Array(13).keys()]);
  assert.deepEqual(
    reopened.frames.slice(0, 12).map((f) => f.size),
    out.frames.map((f) => f.size),
  );
});

test('live MPEG-TS: when storage fails, only frames that were stored are indexed', async () => {
  const clock = { now: 1e6 },
    store = new LiveStore({ segmentBytes: 4096, memoryLimit: 188 * 21 }),
    rec = new TsLiveRecorder({ store, now: () => clock.now }),
    bytes = tsRun(0, 20),
    out = { frames: [] };
  let error = null;
  for (let at = 0; at < bytes.length && !error; at += 1000)
    await rec.feed(bytes.slice(at, at + 1000), out).catch((e) => (error = e));
  assert.ok(error instanceof StoreFullError);
  rec.finish(out);
  const file = frameTimes((await indexFile(await saved(store))).frames);
  assert.ok(file.length > 5);
  assert.ok(out.frames.every((f) => f.transport.packetEnd <= store.size));
  // every stored frame, but for the last: the recording may end part way through it
  assert.deepEqual(frameTimes(out.frames), file.slice(0, -1));
});
