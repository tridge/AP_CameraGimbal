import { test, expect, start } from './helpers.js';

async function clickMap(page) {
  const canvas = page.locator('#map canvas');
  const box = await canvas.boundingBox();
  await page.mouse.click(box.x + box.width / 2, box.y + box.height / 2);
}

test('contours and map click tools work in 2D and 3D', async ({ page }) => {
  await start(page);
  await page.evaluate(() => {
    const map = window.fireViewer.map;
    window.mapToolCalls = { picks: 0, tracks: 0 };
    map.pickGround = () => ({ lat: -35, lon: 149, heightAmslM: 100 });
    map.pickVideoTrack = () => {
      window.mapToolCalls.tracks++;
      return null;
    };
  });

  for (const [mode, sceneMode] of [
    ['2d', 2],
    ['3d', 3],
  ]) {
    await page.locator(`#map-${mode}`).click();
    await page.waitForFunction(
      (value) => window.fireViewer.map.viewer.scene.mode === value,
      sceneMode,
    );
    await page.locator('#map-contours').check();
    expect(await page.evaluate(() => window.fireViewer.map.viewer.scene.globe.material.type)).toBe(
      'ElevationContour',
    );
    await page.locator('#map-contours').uncheck();
    expect(
      await page.evaluate(() => window.fireViewer.map.viewer.scene.globe.material ?? null),
    ).toBeNull();

    await page.evaluate(() => (window.mapToolCalls = { picks: 0, tracks: 0 }));
    await page.locator('#map-measure').click();
    await clickMap(page);
    expect(await page.evaluate(() => window.fireViewer.map.measurePoints.length)).toBe(1);
    expect(await page.evaluate(() => window.mapToolCalls.tracks)).toBe(0);

    await page.evaluate(() => {
      window.fireViewer.map.setPickHandler(() => window.mapToolCalls.picks++);
    });
    await clickMap(page);
    expect(await page.evaluate(() => window.mapToolCalls.picks)).toBe(1);
    expect(await page.evaluate(() => window.fireViewer.map.measurePoints.length)).toBe(1);

    await page.locator('#map-measure').click();
    await clickMap(page);
    expect(await page.evaluate(() => window.mapToolCalls.tracks)).toBe(1);
    await page.locator('#map-measure-clear').click();
  }
});

test('measurement terrain samples refresh and antimeridian legs stay short', async ({ page }) => {
  await start(page);
  const result = await page.evaluate(() => {
    const map = window.fireViewer.map;
    map.clearMeasure();
    map.addMeasurePoint({ lat: 0, lon: 179 });
    map.addMeasurePoint({ lat: 1, lon: -179 });
    const path = [...map.measurePath],
      cache = new WeakMap();
    let scale = 10,
      samples = 0,
      summary;
    map.terrain.samplePoints = (points) => {
      const heights = new Map();
      for (const point of points) {
        if (!cache.has(point)) {
          cache.set(point, scale * point.lat);
          samples++;
        }
        heights.set(point, cache.get(point));
      }
      return heights;
    };
    map.onMeasure = (value) => (summary = value);
    map.drawMeasure();
    const first = { climb: summary.climbM, samples };
    map.drawMeasure();
    const repeatedSamples = samples;
    scale = 20;
    for (const point of [...map.measurePoints, ...map.measurePath]) cache.delete(point);
    map.drawMeasure();
    return {
      first,
      repeatedSamples,
      refreshedClimb: summary.climbM,
      samePath: path.every((point, i) => point === map.measurePath[i]),
      shortRoute: map.measurePath.every((point) => Math.abs(point.lon) > 170),
    };
  });
  expect(result.first.climb).toBe(10);
  expect(result.repeatedSamples).toBe(result.first.samples);
  expect(result.refreshedClimb).toBe(20);
  expect(result.samePath).toBe(true);
  expect(result.shortRoute).toBe(true);
});

test('measurement path remains renderable with missing terrain heights', async ({ page }) => {
  await start(page);
  expect(
    await page.evaluate(() => {
      const map = window.fireViewer.map;
      map.offset = 30;
      let available = 0;
      map.terrain.samplePoints = (points) =>
        new Map(
          points
            .filter(
              (point) =>
                point.fraction === undefined || (available > 0 && point.fraction <= available),
            )
            .map((point) => [point, point.lat * 10]),
        );
      map.addMeasurePoint({ lat: -35, lon: 149 });
      map.addMeasurePoint({ lat: -35.01, lon: 149.01 });
      const results = [];
      for (const mode of ['2d', '3d']) {
        map.setMode(mode);
        for (available of [0, 0.5, 1]) {
          map.drawMeasure();
          map.viewer.scene.render();
          const polyline = map.measureEntities.at(-1).polyline,
            positions = polyline.positions.getValue();
          results.push({
            arcType: polyline.arcType.getValue(),
            clamped: polyline.clampToGround?.getValue() ?? false,
            finite: positions.every((p) => [p.x, p.y, p.z].every(Number.isFinite)),
          });
        }
      }
      return results;
    }),
  ).toEqual([
    { arcType: 0, clamped: false, finite: true },
    { arcType: 0, clamped: false, finite: true },
    { arcType: 0, clamped: false, finite: true },
    { arcType: 0, clamped: false, finite: true },
    { arcType: 0, clamped: false, finite: true },
    { arcType: 0, clamped: false, finite: true },
  ]);
});

test('invalid and duplicate measurement points are ignored', async ({ page }) => {
  await start(page);
  expect(
    await page.evaluate(() => {
      const map = window.fireViewer.map;
      map.clearMeasure();
      map.addMeasurePoint({ lat: 0, lon: -90 });
      map.addMeasurePoint({ lat: 0, lon: 90 });
      map.drawMeasure();
      map.addMeasurePoint({ lat: 1, lon: -89 });
      map.addMeasurePoint({ lat: 1, lon: -89 });
      return { points: map.measurePoints.length, path: map.measurePath.length };
    }),
  ).toEqual({ points: 2, path: 25 });
});

test('Escape closes a dialog before leaving measurement mode', async ({ page }) => {
  await start(page);
  await page.locator('#map-measure').click();
  await page.locator('#settings-button').click();
  await page.keyboard.press('Escape');
  await expect(page.locator('#settings-dialog')).not.toBeVisible();
  await expect(page.locator('#map-measure')).toHaveAttribute('aria-pressed', 'true');
  await page.keyboard.press('Escape');
  await expect(page.locator('#map-measure')).toHaveAttribute('aria-pressed', 'false');
});

test('Escape in a form control does not leave measurement mode', async ({ page }) => {
  await start(page);
  await page.locator('#map-measure').click();
  await page.locator('#offset').focus();
  await page.keyboard.press('Escape');
  await expect(page.locator('#map-measure')).toHaveAttribute('aria-pressed', 'true');
  // a checkbox has no use for Escape of its own
  await page.locator('#map-contours').focus();
  await page.keyboard.press('Escape');
  await expect(page.locator('#map-measure')).toHaveAttribute('aria-pressed', 'false');
});
