// Run against sitl/run_h265_view.py with tools/viewer dependencies installed.
const {createRequire} = require('node:module');
const {resolve} = require('node:path');
const assert = require('node:assert/strict');
const {chromium} = createRequire(resolve(__dirname, '../../tools/viewer/package.json'))('playwright');

async function main() {
  const browser = await chromium.launch({
    executablePath: process.env.CHROME || '/usr/bin/google-chrome',
    args: ['--no-proxy-server', '--host-resolver-rules=MAP camera.test 127.0.0.1'],
  });
  try {
    const password = process.env.CAMERA_WEB_PASSWORD || 'ardupilot';
    const page = await browser.newPage({httpCredentials: {username: 'admin', password}});
    const url = 'http://camera.test:' + (process.env.MT11_SITL_WEB_PORT || '18081') + '/live';
    // Exercise the same native rejection on hosts which have a hardware codec.
    // Fetches from the decoder worker still receive the actual SITL HEVC stream.
    await page.route('**/live/video1.mp4*', route => route.request().resourceType() === 'media'
      ? route.fulfill({contentType: 'video/mp4', body: 'unsupported'})
      : route.continue());
    await page.goto(url, {waitUntil: 'domcontentloaded'});
    if (await page.locator('#password').count()) {
      await page.locator('#password').fill(password);
      await Promise.all([page.waitForNavigation(), page.locator('form').evaluate(form => form.submit())]);
      await page.goto(url, {waitUntil: 'domcontentloaded'});
    }
    assert.equal(await page.evaluate(() => isSecureContext), false);
    const video = page.locator('video');
    const software = () => page.waitForFunction(() => {
      const v = document.querySelector('video');
      return v.srcObject && v.videoWidth > 0 && v.currentTime > 0.5;
    });
    await software();
    assert.match(await page.locator('#live-status').innerText(), /HEVC WASM/);
    const pixels = () => video.evaluate(v => {
      const c = document.createElement('canvas');
      c.width = 16; c.height = 9;
      const ctx = c.getContext('2d');
      ctx.drawImage(v, 0, 0, 16, 9);
      return Array.from(ctx.getImageData(0, 0, 16, 9).data).filter((_, i) => i % 4 !== 3);
    });
    const first = await pixels();
    assert.ok(Math.max(...first) - Math.min(...first) > 100, 'Expected a visible test pattern');
    await page.waitForTimeout(550);
    assert.notDeepEqual(await pixels(), first, 'Expected the pattern to move');
    await video.evaluate(v => v.pause());
    const paused = await video.evaluate(v => v.currentTime);
    await page.waitForTimeout(350);
    assert.ok(Math.abs(await video.evaluate(v => v.currentTime) - paused) < 0.1);
    await video.evaluate(v => v.play());
    await page.waitForFunction(t => document.querySelector('video').currentTime > t + 0.2, paused);
    await page.selectOption('#live-stream', '1');
    await page.waitForFunction(() => {
      const v = document.querySelector('video');
      return !v.srcObject && v.currentSrc.includes('video2.mp4') && v.currentTime > 0.5;
    });
    await page.selectOption('#live-stream', '0');
    await software();
    console.log('PASS plain HTTP, moving HEVC picture, pause/resume, native H.264 and HEVC rejoin');
  } finally {
    await browser.close();
  }
}
main().catch(error => { console.error(error); process.exitCode = 1; });
