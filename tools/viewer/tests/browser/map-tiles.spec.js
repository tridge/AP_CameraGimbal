import { test, expect, start } from './helpers.js';

// Each tile choice replaces the map's one imagery layer and is drawn in 2D and 3D.
test('the tile menu changes the map tiles in 2D and 3D', async ({ page }) => {
  // green map tiles; gray is ESRI's "no imagery here" reference tile
  const [tile, missing] = await page.evaluate(() => {
    const canvas = document.createElement('canvas');
    canvas.width = canvas.height = 256;
    const context = canvas.getContext('2d');
    return ['#20b040', '#cccccc'].map((color) => {
      context.fillStyle = color;
      context.fillRect(0, 0, 256, 256);
      return canvas.toDataURL().split(',')[1];
    });
  });
  const requests = [];
  for (const host of [
    'https://server.arcgisonline.com/**',
    'https://maps.six.nsw.gov.au/**',
    'https://tile.openstreetmap.org/**',
  ])
    await page.route(host, (route) => {
      requests.push(route.request().url());
      return route.fulfill({
        contentType: 'image/png',
        headers: { 'Access-Control-Allow-Origin': '*' },
        body: Buffer.from(
          route.request().url().endsWith('/tile/23/0/0') ? missing : tile,
          'base64',
        ),
      });
    });
  await start(page);
  await expect(page.locator('#map-tiles')).toHaveValue('none');
  // the layers button below the zoom buttons opens the list; a choice closes it
  const choose = async (value) => {
    await page.locator('#map-layers').click();
    await page.locator('#map-tiles').selectOption(value);
    await expect(page.locator('#map-tiles')).toBeHidden();
  };
  // New South Wales, inside every layer's coverage
  await page.evaluate(() => window.fireViewer.map.focus(-33.7, 150.3, 3000));
  // sample the frame inside postRender, before the drawing buffer is cleared
  const drawn = () =>
    page.evaluate(
      () =>
        new Promise((resolve) => {
          const scene = window.fireViewer.map.viewer.scene;
          const remove = scene.postRender.addEventListener(() => {
            const gl = scene.context._gl,
              pixel = new Uint8Array(4);
            gl.readPixels(
              gl.drawingBufferWidth >> 1,
              gl.drawingBufferHeight >> 1,
              1,
              1,
              gl.RGBA,
              gl.UNSIGNED_BYTE,
              pixel,
            );
            remove();
            resolve(pixel[1] > pixel[0] * 2 && pixel[1] > pixel[2] * 2);
          });
          scene.requestRender();
        }),
    );
  for (const [value, pattern] of [
    ['satellite', /server\.arcgisonline\.com\/.*World_Imagery/],
    ['nsw-topo', /maps\.six\.nsw\.gov\.au\/.*NSW_Topo_Map/],
    ['nsw-base', /maps\.six\.nsw\.gov\.au\/.*NSW_Base_Map/],
    ['osm', /tile\.openstreetmap\.org/],
  ])
    for (const mode of ['2d', '3d']) {
      await choose('none');
      await expect
        .poll(() => page.evaluate(() => window.fireViewer.map.viewer.imageryLayers.length))
        .toBe(0);
      await page.locator('#map-' + mode).click();
      requests.length = 0;
      await choose(value);
      await expect
        .poll(() => page.evaluate(() => window.fireViewer.map.configuration.imagery))
        .toBe(value);
      expect(await page.evaluate(() => window.fireViewer.map.viewer.imageryLayers.length)).toBe(1);
      await expect
        .poll(() => requests.some((url) => pattern.test(url)), { message: `${value} ${mode}` })
        .toBe(true);
      await expect
        .poll(drawn, { message: `${value} drawn in ${mode}`, timeout: 20_000 })
        .toBe(true);
    }
  // the Google layers cannot be chosen without their key
  await page.locator('#map-layers').click();
  for (const keyed of ['google', 'google-hybrid', 'google-terrain'])
    await expect(page.locator(`#map-tiles option[value=${keyed}]`)).toBeDisabled();
  // arrow keys step through the list without closing it; Enter closes it
  await page.locator('#map-tiles').press('ArrowUp');
  await expect(page.locator('#map-tiles')).toBeVisible();
  await expect(page.locator('#map-tiles')).toHaveValue('nsw-base');
  await page.locator('#map-tiles').press('Enter');
  await expect(page.locator('#map-tiles')).toBeHidden();
  await expect(page.locator('#map-layers')).toBeFocused();
});

test('a tile choice preserves settings while startup terrain is preparing', async ({ page }) => {
  let releaseTerrain;
  const terrainReleased = new Promise((resolve) => (releaseTerrain = resolve));
  await page.route('**/viewer-config.js', (route) =>
    route.fulfill({
      contentType: 'text/javascript',
      body: `window.VIEWER_CONFIG=${JSON.stringify({
        imagery: 'none',
        googleMapsApiKey: 'startup-key',
        terrainUrl: '/viewer/startup-terrain/',
        terrainDatum: 'amsl',
        amslToEllipsoidMetres: 31,
      })};`,
    }),
  );
  await page.route('**/startup-terrain/layer.json', async (route) => {
    await terrainReleased;
    await route.fulfill({
      json: {
        tilejson: '2.1.0',
        format: 'quantized-mesh-1.0',
        version: '1.0.0',
        scheme: 'tms',
        projection: 'EPSG:4326',
        tiles: ['{z}/{x}/{y}.terrain'],
        maxzoom: 0,
        available: [[{ startX: 0, startY: 0, endX: 1, endY: 0 }]],
      },
    });
  });
  try {
    await start(page);
    await page.evaluate(() => {
      const { map } = window.fireViewer,
        imageryProvider = map.imageryProvider.bind(map);
      map.imageryProvider = (config) => {
        if (config.imagery === 'google') {
          window.preparedGoogleKey = config.googleMapsApiKey;
          return Promise.resolve(null);
        }
        return imageryProvider(config);
      };
    });
    await page.locator('#map-layers').click();
    await page.locator('#map-tiles').selectOption('google');
    await expect
      .poll(() => page.evaluate(() => window.fireViewer.state.config.imagery))
      .toBe('google');
    expect(await page.evaluate(() => window.preparedGoogleKey)).toBe('startup-key');
    await page.locator('#settings-button').click();
    await expect(page.locator('#google-key')).toHaveValue('startup-key');
    await expect(page.locator('#terrain-url')).toHaveValue('/viewer/startup-terrain/');
    await expect(page.locator('#terrain-datum')).toHaveValue('amsl');
    await expect(page.locator('#geoid-offset')).toHaveValue('31');
  } finally {
    releaseTerrain();
  }
});

test('the latest tile choice wins, and a failed one leaves the tiles as they are', async ({
  page,
}) => {
  await start(page);
  const {
    start: starting,
    failed,
    latest,
  } = await page.evaluate(async () => {
    const { map } = window.fireViewer,
      pending = new Map(),
      select = document.querySelector('#map-tiles'),
      start = map.configuration.imagery,
      choose = (imagery) => {
        select.value = imagery;
        select.dispatchEvent(new Event('change'));
      },
      settle = () => new Promise((resolve) => setTimeout(resolve)),
      shown = () => [map.configuration.imagery, select.value];
    map.imageryProvider = ({ imagery }) =>
      new Promise((resolve, reject) => pending.set(imagery, { resolve, reject }));
    // an overtaken choice is dropped, even when the one that overtook it fails
    choose('osm');
    choose('nsw-topo');
    pending.get('osm').resolve(null);
    await settle();
    pending.get('nsw-topo').reject(new Error('failed'));
    await settle();
    const failed = shown();
    choose('none');
    choose('osm');
    pending.get('osm').resolve(null);
    pending.get('none').resolve(null);
    await settle();
    return { start, failed, latest: shown() };
  });
  expect(failed).toEqual([starting, starting]);
  expect(latest).toEqual(['osm', 'osm']);
  expect(latest[0]).not.toBe(starting);
});

test('a map click shows a copyable decimal position', async ({ page, context }) => {
  await context.grantPermissions(['clipboard-read', 'clipboard-write']);
  await start(page);
  await expect(page.locator('#map-click-copy')).toBeDisabled();
  await page.evaluate(() => window.fireViewer.map.focus(-35.363262, 149.165237, 2000));
  const box = await page.locator('#map canvas').boundingBox();
  await expect(async () => {
    await page.mouse.click(box.x + box.width / 2, box.y + box.height / 2);
    await expect(page.locator('#map-click-position')).toHaveText(/^-35\.36\d{4}, 149\.16\d{4}$/, {
      timeout: 1000,
    });
  }).toPass();
  await page.locator('#map-click-copy').click();
  expect(await page.evaluate(() => navigator.clipboard.readText())).toBe(
    await page.locator('#map-click-position').textContent(),
  );
});
