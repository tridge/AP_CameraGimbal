import test from 'node:test';
import assert from 'node:assert/strict';
import {
  colorize,
  adjustRgba,
  sampleRange,
  stretch,
  celsius,
  toneTable,
  toneForCalibration,
  TONE,
} from '../src/domain/thermal.js';

const rgb = (rgba, i) => [...rgba.slice(i * 4, i * 4 + 3)];
test('gamma changes the display curve after windowing without changing sample precision or data', () => {
  const pixels = new Uint16Array([0, 1, 4, 16384, 32768, 65535]),
    original = pixels.slice();
  const linear = colorize(pixels, 'White hot', [0, 65535]);
  const dark = colorize(pixels, 'White hot', [0, 65535], { gamma: 2 });
  const bright = colorize(pixels, 'White hot', [0, 65535], { gamma: 0.1 });
  assert.equal(dark[0], 0);
  assert.equal(dark[20], 255);
  assert.ok(dark[16] < linear[16]);
  assert.ok(bright[16] > linear[16]);
  assert.ok(bright[4] > 0, 'faint raw differences must survive until gamma mapping');
  assert.deepEqual(pixels, original);
  for (const gamma of [0, -1, NaN, Infinity, 6])
    assert.throws(() => colorize(pixels, 'White hot', [0, 65535], { gamma }));
});

test('GloryHot keeps every sample at/below Low grayscale and every warmer sample colored', () => {
  const pixels = [-5, 0, 5, 10, 10.01, 15, 20, 100],
    original = [...pixels];
  for (const gamma of [0.5, 1, 2]) {
    const image = colorize(pixels, 'GloryHot', [10, 20], { gamma });
    for (let i = 0; i < 4; i++) assert.equal(new Set(rgb(image, i)).size, 1);
    for (let i = 4; i < pixels.length; i++) assert.ok(new Set(rgb(image, i)).size > 1);
    assert.deepEqual(rgb(image, 6), [255, 0, 0]);
    assert.deepEqual(rgb(image, 7), rgb(image, 6));
    assert.ok(image[0] < image[12], 'grayscale retains cool scene structure');
  }
  const a = colorize(pixels, 'GloryHot', [10, 20]),
    b = colorize(pixels, 'GloryHot', [10, 30]);
  assert.notDeepEqual(rgb(a, 5), rgb(b, 5), 'High controls the hot colour ramp');
  assert.deepEqual(pixels, original);
});

test('display limits work in calibrated Celsius, explicit raw counts and RGB intensity', () => {
  const pixels = new Uint16Array([17536, 18000, 19000]);
  const metadata = { temperature_scale_k: 1 / 64, temperature_offset_k: 0 };
  const range = stretch(pixels, [5, 25], metadata);
  assert.deepEqual(stretch(pixels, new Int16Array([20, 30]), metadata), [18761.6, 19401.6]);
  assert.ok(Math.abs(celsius(range[0], metadata) - 5) < 1e-10);
  assert.ok(Math.abs(celsius(range[1], metadata) - 25) < 1e-10);
  assert.deepEqual(stretch(pixels, [17500, 19000], null, { raw: true }), [17500, 19000]);
  assert.throws(() => stretch(pixels, [5, 25], null));
  assert.throws(() => stretch(pixels, [20, 10], null, { raw: true }));
  assert.deepEqual(sampleRange(new Uint16Array([10, 10])), [10, 11]);
  assert.deepEqual(sampleRange(pixels), [17536, 19000]);
});

test('calibrated GloryHot keeps exact Celsius boundaries gray without rounding fractional limits', () => {
  const pixels = new Uint16Array([30000, 30315, 30316]);
  const metadata = { temperature_scale_k: 0.01, temperature_offset_k: 0 };
  // 30 C converts to 30314.999999999996 without roundoff correction.
  const typed = stretch(pixels, [30, 40], metadata);
  const automatic = stretch(pixels, [celsius(30315, metadata), celsius(30316, metadata)], metadata);
  for (const limits of [typed, automatic]) {
    assert.equal(limits[0], 30315);
    const image = colorize(pixels, 'GloryHot', limits);
    assert.equal(new Set(rgb(image, 1)).size, 1);
    assert.ok(new Set(rgb(image, 2)).size > 1);
  }
  const fractional = stretch(pixels, [celsius(30315.25, metadata), 40], metadata);
  assert.ok(Math.abs(fractional[0] - 30315.25) < 1e-9);
  const narrow = stretch(pixels, [30 - 1e-13, 30 + 1e-13], metadata);
  assert.ok(narrow[1] > narrow[0], 'roundoff correction must not collapse a valid window');
  for (const calibration of [
    { temperature_scale_k: 0.01, temperature_offset_k: 300 },
    { temperature_scale_k: 0.03, temperature_offset_k: 0 },
  ]) {
    const limits = stretch(pixels, [celsius(1, calibration), celsius(2, calibration)], calibration);
    assert.deepEqual(limits, [1, 2]);
  }
});

test('Original RGB supports manual levels and gamma, preserving source bytes and alpha', () => {
  const source = new Uint8ClampedArray([20, 80, 160, 130, 255, 128, 0, 255]),
    copy = source.slice();
  assert.deepEqual(adjustRgba(source, [0, 255]), source);
  const levels = adjustRgba(source, [0, 160]),
    gamma = adjustRgba(source, [0, 255], { gamma: 2 });
  assert.equal(levels[2], 255);
  assert.equal(gamma[3], 130);
  assert.ok(gamma[1] < source[1]);
  assert.deepEqual(source, copy);
});

// a 10..20 °C background at 0.04 K a count, with a few samples of a source
function toneFrame(hot) {
  const metadata = { temperature_scale_k: 0.04, temperature_offset_k: 0 },
    count = (c) => Math.round((c + 273.15) / 0.04),
    pixels = new Uint16Array(20000 + (hot ? 20 : 0));
  for (let i = 0; i < 20000; i++) pixels[i] = count(10 + (10 * i) / 20000);
  for (let i = 20000; i < pixels.length; i++) pixels[i] = count(100 + 2.5 * (i - 20000));
  return { metadata, count, pixels };
}
test('automatic colours give the background the lower palette and a heat source the top', () => {
  const { metadata, count, pixels } = toneFrame(true),
    tone = toneTable(pixels, metadata),
    split = 255 * TONE.bg;
  const kneeC = celsius(tone.knee, metadata);
  assert.ok(kneeC > 19.5 && kneeC < 22, `knee ${kneeC}`);
  assert.ok(Math.abs(celsius(tone.low, metadata) - 10) < 0.2);
  assert.ok(Math.abs(celsius(tone.top, metadata) - kneeC - TONE.topC) < 1e-6);
  assert.ok(tone.table[count(15)] > 60 && tone.table[count(15)] < 95);
  assert.ok(Math.abs(tone.table[Math.floor(tone.knee)] - split) < 6);
  assert.ok(tone.table[count(30)] > 200 && tone.table[count(30)] < 255);
  assert.equal(tone.table[count(100)], 255);
  assert.equal(tone.table[65535], 255);
  assert.equal(tone.table[Math.ceil(tone.top) - 10], 254, 'the top colour only at the top');
  for (let i = count(5); i < count(160); i++) assert.ok(tone.table[i + 1] >= tone.table[i]);
  // a frame with no source keeps to the lower part
  const calm = toneFrame(false);
  assert.ok(toneTable(calm.pixels, calm.metadata).table[calm.count(20)] <= Math.round(split) + 1);
  assert.throws(() => toneTable(pixels, null));
  // a uniform frame
  const flat = toneTable(new Uint16Array(100).fill(count(15)), metadata);
  assert.ok(flat.knee > flat.low && flat.table[count(15)] < split);
});
test('automatic colours: the knee stays in the sky when it fills most of the frame', () => {
  const { metadata, count } = toneFrame(false),
    pixels = new Uint16Array(30000);
  for (let i = 0; i < 18000; i++) pixels[i] = count(-40 + (5 * i) / 18000);
  for (let i = 18000; i < 30000; i++) pixels[i] = count(10 + (15 * (i - 18000)) / 12000);
  const tone = toneTable(pixels, metadata),
    kneeC = celsius(tone.knee, metadata);
  assert.ok(kneeC > -36 && kneeC < -34, `knee ${kneeC}`);
  assert.ok(tone.table[count(15)] > 255 * TONE.bg);
});
test('automatic colours: a large fire is not background', () => {
  const { metadata, count } = toneFrame(false);
  // ground at 10..20 °C with a fire over part of the frame: spread out, all at one
  // temperature, or joined to the ground by a warm tail
  for (const share of [0.2, 0.3, 0.6])
    for (const fire of [(f) => 200 + 400 * f, () => 300, (f) => 20 + 310 * f]) {
      const pixels = new Uint16Array(20000),
        ground = 20000 * (1 - share);
      for (let i = 0; i < ground; i++) pixels[i] = count(10 + (10 * i) / ground);
      for (let i = ground; i < 20000; i++) pixels[i] = count(fire((i - ground) / (20000 - ground)));
      const tone = toneTable(pixels, metadata),
        kneeC = celsius(tone.knee, metadata);
      assert.ok(kneeC <= (share > 0.5 ? TONE.ambientC : 40), `knee ${kneeC} at ${share}`);
      assert.equal(tone.table[count(300)], 255);
      const glory = colorize(new Uint16Array([count(300)]), 'GloryHot', null, { tone });
      assert.deepEqual(rgb(glory, 0), [255, 0, 0]);
    }
});
test('automatic colours: GloryHot is grey for the background and coloured above it', () => {
  const { metadata, count, pixels } = toneFrame(true),
    tone = toneTable(pixels, metadata),
    samples = new Uint16Array([count(12), count(18), count(30), count(140)]),
    image = colorize(samples, 'GloryHot', null, { tone });
  for (const i of [0, 1]) assert.equal(new Set(rgb(image, i)).size, 1);
  assert.ok(image[0] < image[4]);
  assert.ok(new Set(rgb(image, 2)).size > 1);
  assert.deepEqual(rgb(image, 3), [255, 0, 0]);
  const white = colorize(samples, 'White hot', null, { tone });
  assert.ok(white[0] < white[4] && white[4] < white[8] && white[12] === 255);
});

test('automatic colours keep the knee on the ground as a hot source fills the frame', () => {
  const { metadata, count } = toneFrame(false);
  for (const ground of [40, 60]) {
    const pixels = new Uint16Array(100).fill(count(100)).fill(count(20), 0, ground);
    const tone = toneTable(pixels, metadata);
    assert.ok(Math.abs(celsius(tone.knee, metadata) - 20) < 1);
    assert.equal(tone.table[count(100)], 255);
  }
});

test('pixels tied at Low map to the coldest colour', () => {
  const { metadata, count } = toneFrame(false);
  const pixels = new Uint16Array(100).fill(count(20)).fill(count(30), 80);
  const tone = toneTable(pixels, metadata);
  assert.equal(tone.low, count(20));
  assert.equal(tone.table[tone.low], 0);
  assert.ok(tone.table[count(30)] > 255 * TONE.bg);
});

test('automatic colours respect the ambient ceiling even below detector count zero', () => {
  for (const [offset, scale, sample] of [
    [273.15, 1, 300],
    [400, 1, 0],
    [400, 1e-8, 1],
  ]) {
    const metadata = { temperature_offset_k: offset, temperature_scale_k: scale };
    const pixels = new Uint16Array(10).fill(sample);
    const tone = toneTable(pixels, metadata);
    assert.ok(Math.abs(celsius(tone.knee, metadata) - TONE.ambientC) < 1e-9);
    assert.equal(tone.low, tone.knee);
    assert.ok(tone.top > tone.low);
    assert.deepEqual(rgb(colorize(pixels, 'GloryHot', null, { tone }), 0), [255, 0, 0]);
  }
});

test('background quantiles include the detector count at 80 °C and exclude the next count', () => {
  const metadata = { temperature_scale_k: 0.05, temperature_offset_k: 0 };
  const ambient = 7063;
  for (const count of [ambient, ambient + 1]) {
    const pixels = new Uint16Array(1001).fill(count);
    pixels[0] = 5863; // 20 °C
    const tone = toneTable(pixels, metadata);
    if (count === ambient) {
      assert.equal(tone.knee, ambient);
      assert.ok(tone.table[count] < 255);
    } else {
      assert.ok(celsius(tone.knee, metadata) < 21);
      assert.equal(tone.table[count], 255);
    }
  }
});

test('a frozen tone curve follows temperatures across calibration changes', () => {
  const { pixels, count, metadata } = toneFrame(true);
  const tone = toneTable(pixels, metadata);
  assert.equal(toneForCalibration(tone, metadata), tone);
  const changed = { temperature_scale_k: 0.02, temperature_offset_k: 2 };
  const remapped = toneForCalibration(tone, changed);
  for (const c of [10, 15, 20, 30, 100])
    assert.equal(remapped.table[2 * count(c) - 100], tone.table[count(c)]);
  assert.ok(Math.abs(celsius(remapped.knee, changed) - celsius(tone.knee, metadata)) < 1e-9);
});

test('a uniform background stays at the coldest colour as the peak changes', () => {
  const { count, metadata } = toneFrame(false);
  const pixels = new Uint16Array(10002).fill(count(20));
  pixels[0] = count(0);
  for (const peak of [100, 300]) {
    pixels[pixels.length - 1] = count(peak);
    const tone = toneTable(pixels, metadata);
    assert.equal(tone.low, count(20));
    assert.equal(tone.table[count(20)], 0);
  }
});

test('a frozen curve from a uniform 150 °C frame colours cooler heat sources', () => {
  const metadata = { temperature_scale_k: 1, temperature_offset_k: 273.15 };
  const tone = toneTable(new Uint16Array(100).fill(150), metadata);
  assert.equal(tone.top, 110);
  assert.ok(tone.table[95] > 255 * TONE.bg && tone.table[95] < 255);
  assert.equal(tone.table[120], 255);
});

test('a frozen heat ramp extends beyond the original detector range', () => {
  const original = { temperature_scale_k: 1, temperature_offset_k: 273.15 - 65515 };
  const changed = { temperature_scale_k: 1, temperature_offset_k: 273.15 };
  const tone = toneTable(new Uint16Array([65535]), original);
  const remapped = toneForCalibration(tone, changed);
  const expected = toneTable(new Uint16Array([20]), changed);
  for (const temperature of [20, 21, 22, 35, 50, 51, 120])
    assert.equal(remapped.table[temperature], expected.table[temperature]);
});

test('a frozen GloryHot knee stays grey at the same temperature', () => {
  const metadata = { temperature_scale_k: 0.02, temperature_offset_k: 0 };
  const tone = toneTable(new Uint16Array([14657]), metadata);
  assert.equal(tone.knee, 14682);
  const remapped = toneForCalibration(tone, { ...metadata, temperature_scale_k: 0.01 });
  const image = colorize(new Uint16Array([29364, 29365]), 'GloryHot', null, { tone: remapped });
  assert.equal(new Set(rgb(image, 0)).size, 1);
  assert.ok(new Set(rgb(image, 1)).size > 1);
});

test('a frozen linear background preserves shading between detector counts', () => {
  const metadata = { temperature_scale_k: 1, temperature_offset_k: 273.15 };
  const tone = toneTable(new Uint16Array([20]), metadata);
  const remapped = toneForCalibration(tone, { ...metadata, temperature_scale_k: 0.25 });
  assert.deepEqual([...remapped.table.slice(80, 85)], [0, 38, 77, 115, 153]);
});

test('the number of hot pixels does not change the background knee', () => {
  const { metadata, count } = toneFrame(false);
  const knee = (hot) => {
    const pixels = new Uint16Array(400 + hot).fill(count(200));
    for (let i = 0; i < 400; i++) pixels[i] = count(10 + (10 * i) / 399);
    return toneTable(pixels, metadata).knee;
  };
  assert.ok(knee(500) >= count(19.9));
  assert.equal(knee(40000), knee(500));
});
