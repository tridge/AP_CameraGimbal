import { readFile } from 'node:fs/promises';
import { openMedia } from '../../src/media/containers.js';
import { headBytes, join, liveCluster, muxHead, videoCluster } from '../helpers/live-stream.js';
import { test, expect, fixture, start, openFile } from './helpers.js';

test.use({ bypassCSP: true });

const marker = (page) => page.evaluate(() => window.fireViewer.thermalMarker);
const row = (page, name) =>
  page.locator('.telemetry-panel dt', { hasText: new RegExp(`^${name}$`) }).locator('+ dd');
test('enabling the thermal inset repaints the paused RGB frame', async ({ page }) => {
  async function indexed(name) {
    const source = await openMedia(new Blob([await readFile(fixture(name))]));
    for await (const batch of source.index()) void batch;
    return source;
  }
  const rgb = await indexed('rgb.mkv'),
    thermal = await indexed('thermal.mkv'),
    stream = join(
      headBytes(muxHead(1, thermal.tracks[0].codecPrivate, rgb.tracks[0])),
      liveCluster(1000, 0, { payload: await thermal.readPacket(thermal.frames[10]) }),
      videoCluster(1000, 0, true, await rgb.readPacket(rgb.frames[0])),
    );
  await page.routeWebSocket('wss://relay.test/mux/1,3', (socket) =>
    socket.send(Buffer.from(stream)),
  );
  await page.goto('./?live=' + encodeURIComponent('wss://relay.test/mux/1,3'));
  await page.getByRole('button', { name: 'Pause video' }).click();
  await page.locator('#track-mode').selectOption('rgb');
  await expect(row(page, 'Hottest point')).toHaveCount(0);
  // Look for the orange ring around the projected pixel in the 320 x 240 video.
  const x =
    160 + ((339.5 - 320) * (320 / 640) * Math.tan((12.1 * Math.PI) / 180)) / Math.tan(Math.PI / 6);
  const ring = () =>
    page.locator('#video-canvas').evaluate((canvas, x) => {
      const { data } = canvas.getContext('2d').getImageData(Math.round(x) - 10, 110, 21, 21);
      for (let i = 0; i < data.length; i += 4)
        if (data[i] === 255 && data[i + 1] === 90 && data[i + 2] === 54) return true;
      return false;
    }, x);
  expect(await ring()).toBe(false);
  await page.locator('#track-mode').selectOption('pip');
  await expect(row(page, 'Hottest point')).toHaveText('339, 255 of 640 × 512');
  expect((await marker(page)).x).toBeCloseTo(x, 5);
  expect(await ring()).toBe(true);
  expect(await page.evaluate(() => window.fireViewer.state.playing)).toBe(false);

  const before = await marker(page);
  await page.locator('#video-canvas').evaluate((canvas) => {
    const ctx = canvas.getContext('2d'),
      arc = ctx.arc.bind(ctx);
    ctx.arc = (x, y, ...args) => {
      canvas.dataset.ringCenter = JSON.stringify([x, y]);
      arc(x, y, ...args);
    };
  });
  await page.locator('#rotation').selectOption('180');
  const center = JSON.parse(await page.locator('#video-canvas').getAttribute('data-ring-center'));
  expect(center[0]).toBeCloseTo(320 - before.x, 5);
  expect(center[1]).toBeCloseTo(240 - before.y, 5);

  await page.locator('#track-mode').selectOption('thermal');
  await page.waitForFunction(() => window.fireViewer.state.decoded?.kind === 'gray16');
  await page.locator('#rotation').selectOption('180');
  await page.locator('#track-mode').selectOption('pip');
  await expect(row(page, 'Thermal sample')).toHaveText('This frame');
  expect((await marker(page)).x).toBeCloseTo(320 - x, 5);
});

test('a raw thermal recording is marked at the hottest of its own pixels', async ({ page }) => {
  await start(page);
  await openFile(page, fixture('thermal.mkv'), { kind: 'gray16' });
  const found = await page.evaluate(() => {
    const d = window.fireViewer.state.decoded;
    let high = 0;
    for (let i = 1; i < d.width * d.height; i++) if (d.data[i] > d.data[high]) high = i;
    return { x: high % d.width, y: Math.floor(high / d.width), width: d.width, height: d.height };
  });
  const at = await marker(page);
  expect(at.inside).toBe(true);
  expect(at.held).toBe(false);
  expect(at.x).toBeCloseTo(found.x + 0.5, 6);
  expect(at.y).toBeCloseTo(found.y + 0.5, 6);
  await expect(row(page, 'Hottest point')).toHaveText(
    `${found.x}, ${found.y} of ${found.width} × ${found.height}`,
  );
  // its minimum and maximum are already listed by the frame's own row
  await expect(row(page, 'Thermal min / max')).toHaveCount(0);
});

test('recordings without a thermal sample show no marker rows', async ({ page }) => {
  await start(page);
  await openFile(page, fixture('rgb.mp4'), { kind: 'rgba' });
  expect(await marker(page)).toBeNull();
  await expect(row(page, 'Hottest point')).toHaveCount(0);
});
