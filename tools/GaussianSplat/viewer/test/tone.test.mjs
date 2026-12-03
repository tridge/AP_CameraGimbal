import assert from 'node:assert/strict';
import test from 'node:test';
import { TONE, manualLow, toneCurve } from '../src/tone.js';

function level(tone, t) {
  const g = Math.sqrt(Math.min(1, Math.max(0, (t - tone.t0) / tone.span))) * (tone.table.length - 1);
  const fraction = g - Math.floor(g);
  return (1 - fraction) * tone.table[Math.floor(g)] + fraction * tone.table[Math.ceil(g)];
}

// a 10..20 °C background, with a few pixels of a source when hot
function view(hot) {
  const temps = Array.from({ length: 20000 }, (_, i) => 10 + (10 * i) / 20000);
  return hot ? temps.concat(Array.from({ length: 20 }, (_, i) => 100 + 2.5 * i)) : temps;
}

test('the background takes the lower part of the palette and a source the top', () => {
  const tone = toneCurve(view(true), 150);
  const at = (t) => level(tone, t);
  assert.ok(tone.kneeC > 19.5 && tone.kneeC < 22, `knee ${tone.kneeC}`);
  assert.ok(Math.abs(tone.lowC - 10) < 0.2);
  assert.equal(tone.topC, tone.kneeC + TONE.TOP_C);
  assert.ok(at(15) > 60 && at(15) < 95);
  assert.ok(Math.abs(at(tone.kneeC) - 255 * TONE.BG) < 6);
  assert.ok(at(30) > 200 && at(30) < 255);
  assert.equal(at(100), 255);
  for (let g = 1; g < 512; g++) assert.ok(tone.table[g] >= tone.table[g - 1]);
});

test('a view with no source keeps to the lower part, with room above for one', () => {
  const tone = toneCurve(view(false), 20);
  assert.ok(level(tone, 20) <= Math.round(255 * TONE.BG) + 1);
  const near = level(tone, tone.kneeC + TONE.TOP_C - 0.5);
  assert.ok(near > 245 && near < 255, `near the top ${near}`);
  assert.equal(tone.table[511], 255);
});

test('the knee stays in the sky when it fills most of the frame', () => {
  const temps = Array.from({ length: 30000 }, (_, i) =>
    i < 18000 ? -40 + (5 * i) / 18000 : 10 + (15 * (i - 18000)) / 12000,
  );
  const tone = toneCurve(temps, 25);
  assert.ok(tone.kneeC > -36 && tone.kneeC < -34, `knee ${tone.kneeC}`);
  assert.ok(level(tone, 15) > 255 * TONE.BG);
});

test('a large fire is not background', () => {
  // ground at 10..20 °C with a fire over part of the view: spread out, all at one
  // temperature, or joined to the ground by a warm tail
  for (const share of [0.2, 0.3, 0.6]) {
    for (const fire of [(f) => 200 + 400 * f, () => 300, (f) => 20 + 310 * f]) {
      const ground = 20000 * (1 - share);
      const temps = Array.from({ length: 20000 }, (_, i) =>
        i < ground ? 10 + (10 * i) / ground : fire((i - ground) / (20000 - ground)),
      ).sort((a, b) => a - b);
      const tone = toneCurve(temps, temps[temps.length - 1]);
      assert.ok(tone.kneeC <= (share > 0.5 ? TONE.AMBIENT_C + 1 : 40), `knee ${tone.kneeC} at ${share}`);
      assert.equal(level(tone, 300), 255);
    }
  }
});

test('the knee stays on the ground as a hot source fills the view', () => {
  for (const ground of [40, 60]) {
    const temps = Array(100).fill(100).fill(20, 0, ground);
    const tone = toneCurve(temps, 100);
    assert.ok(Math.abs(tone.kneeC - 20) < 1);
    assert.equal(level(tone, 100), 255);
  }
});

test('pixels tied at Low map to the coldest colour', () => {
  const temps = Array(100).fill(20).fill(30, 80);
  const tone = toneCurve(temps, 30);
  assert.equal(tone.lowC, 20);
  assert.equal(level(tone, tone.lowC), 0);
  assert.ok(level(tone, 30) > 255 * TONE.BG);
});

test('a uniformly hot view reaches the top colour', () => {
  const tone = toneCurve(Array(100).fill(300), 300);
  assert.equal(tone.kneeC, TONE.AMBIENT_C);
  assert.equal(tone.lowC, tone.kneeC);
  assert.ok(tone.topC > tone.lowC);
  assert.equal(level(tone, 20), 0);
  assert.equal(level(tone, 300), 255);
});

test('background quantiles include samples at the ambient ceiling and exclude hotter neighbours', () => {
  for (const t of [80, 80.01]) {
    const tone = toneCurve([20, ...Array(1000).fill(t)], t);
    if (t === 80) {
      assert.equal(tone.kneeC, 80);
      assert.ok(tone.lowC <= tone.kneeC);
      assert.ok(level(tone, t) < 255);
    } else {
      assert.ok(tone.kneeC < 21);
      assert.equal(level(tone, t), 255);
    }
  }
});

test('a uniform background stays at the coldest colour as the peak changes', () => {
  for (const peak of [100, 300]) {
    const tone = toneCurve([0, ...Array(10000).fill(20), peak], peak);
    assert.equal(tone.lowC, 20);
    assert.equal(level(tone, 20), 0);
  }
});

test('linear filtering reaches the top colour exactly at High with a distant peak', () => {
  const tone = toneCurve(view(false).concat(600), 600);
  assert.ok(level(tone, tone.topC - 0.01) < 255);
  assert.equal(level(tone, tone.topC), 255);
  assert.equal(level(tone, 600), 255);
});

test('changing one hot pixel leaves the background curve unchanged', () => {
  const ground = view(false);
  assert.deepEqual(toneCurve(ground.concat(600), 600), toneCurve(ground.concat(100), 100));
});

test('the number of hot pixels does not change the background knee', () => {
  const ground = Array.from({ length: 400 }, (_, i) => 10 + (10 * i) / 399);
  const knee = (hot) => toneCurve(ground.concat(Array(hot).fill(200)), 200).kneeC;
  assert.ok(knee(500) >= 19.9);
  assert.equal(knee(40000), knee(500));
});

test('manual Low preserves the exact automatic cutoff for each palette', () => {
  const tone = toneCurve([10.047, 20, 30], 30);
  assert.equal(manualLow(tone, false), 10.047);
  assert.equal(manualLow(tone, true), tone.kneeC);
});
