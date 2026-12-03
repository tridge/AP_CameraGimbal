import { finite } from './time.js';
export const PALETTES = {
  'White hot': [
    [0, 0, 0],
    [255, 255, 255],
  ],
  'Black hot': [
    [255, 255, 255],
    [0, 0, 0],
  ],
  Inferno: [
    [0, 0, 4],
    [66, 10, 104],
    [147, 38, 103],
    [221, 81, 58],
    [252, 165, 10],
    [252, 255, 164],
  ],
  Iron: [
    [0, 0, 0],
    [45, 0, 70],
    [130, 0, 70],
    [220, 45, 0],
    [255, 160, 20],
    [255, 255, 220],
  ],
  Viridis: [
    [68, 1, 84],
    [59, 82, 139],
    [33, 145, 140],
    [94, 201, 98],
    [253, 231, 37],
  ],
  GloryHot: [
    [20, 0, 200],
    [0, 150, 255],
    [0, 220, 120],
    [255, 235, 0],
    [255, 110, 0],
    [255, 0, 0],
  ],
};
export function calibration(metadata) {
  const scale = metadata?.temperature_scale_k,
    offset = metadata?.temperature_offset_k;
  return finite(scale) && scale > 0 && finite(offset) ? { scale, offset } : null;
}
export function celsius(value, metadata) {
  const c = calibration(metadata);
  return c && finite(value) ? value * c.scale + c.offset - 273.15 : null;
}
export function paletteTable(name) {
  const stops = PALETTES[name];
  if (!stops) throw new Error('Unknown thermal palette.');
  const table = new Uint8Array(256 * 3);
  for (let i = 0; i < 256; i++) {
    const t = (i / 255) * (stops.length - 1),
      j = Math.min(stops.length - 2, Math.floor(t)),
      f = t - j;
    for (let c = 0; c < 3; c++)
      table[i * 3 + c] = Math.round(stops[j][c] * (1 - f) + stops[j + 1][c] * f);
  }
  return table;
}
export function sampleRange(pixels) {
  let low = Infinity,
    high = -Infinity;
  for (const value of pixels) {
    low = Math.min(low, value);
    high = Math.max(high, value);
  }
  if (!finite(low) || !finite(high)) throw new Error('No finite display samples.');
  return [low, Math.max(low + 1, high)];
}
function validateLimits(low, high) {
  if (!finite(low) || !finite(high) || high <= low) throw new Error('High must exceed Low.');
}
function validateGamma(gamma) {
  if (!finite(gamma) || gamma < 0.1 || gamma > 5)
    throw new Error('Gamma must be between 0.1 and 5.');
}
// Celsius arithmetic can put an exact detector count a few ULPs from its integer value.
function snapCount(count, degrees, cal) {
  const integer = Math.round(count);
  const tolerance =
    (8 * Number.EPSILON * Math.max(1, Math.abs(degrees), 273.15, Math.abs(cal.offset))) / cal.scale;
  return Math.abs(count - integer) <= tolerance ? integer : count;
}
export function stretch(pixels, fixedRange, metadata, { raw = false } = {}) {
  if (fixedRange) {
    const [low, high] = fixedRange;
    validateLimits(low, high);
    if (raw) return [low, high];
    const cal = calibration(metadata);
    if (!cal) throw new Error('Fixed Celsius limits require calibrated raw thermal pixels.');
    const converted = [low, high].map((value) => (value + 273.15 - cal.offset) / cal.scale);
    const snapped = converted.map((value, i) => snapCount(value, fixedRange[i], cal));
    return snapped[1] > snapped[0] ? snapped : converted;
  }
  const hist = new Uint32Array(65536);
  for (const value of pixels) hist[value]++;
  let low = 0,
    high = 65535,
    total = 0;
  for (let i = 0; i < hist.length; i++) {
    total += hist[i];
    if (total >= pixels.length * 0.01) {
      low = i;
      break;
    }
  }
  total = 0;
  for (let i = 0; i < hist.length; i++) {
    total += hist[i];
    if (total >= pixels.length * 0.99) {
      high = i;
      break;
    }
  }
  return [low, Math.max(low + 1, high)];
}
// The automatic colours. The palette is split at bg: its lower part shows the frame's own
// background (ground, canopy), from its cold end up to the "knee", where the background's
// histogram runs out. Its upper part is a fixed log scale of degrees above the knee, so the
// top colour is reached only by a real heat source and means the same in every frame.
export const TONE = {
  bg: 0.6, // share of the palette given to the background
  equalised: 0.5, // background: blend of linear (0) and histogram equalised (1)
  lowQuantile: 0.005, // shown as the coldest colour
  density: 0.002, // knee: pixel density, as a fraction of the peak density
  windowC: 1, // window the density is measured over, °C
  softC: 3, // softness of the log scale above the knee, °C
  topC: 30, // °C above the knee that reach the top colour
  reachC: 20, // the knee is at most this far above the median, °C
  ambientC: 80, // nothing hotter than this is background
};
function backgroundColour(linear, equalised = linear) {
  return Math.round(255 * TONE.bg * ((1 - TONE.equalised) * linear + TONE.equalised * equalised));
}
const hotNorm = Math.log1p(TONE.topC / TONE.softC);
function hotColour(degreesAboveKnee) {
  if (degreesAboveKnee >= TONE.topC) return 255;
  const p = TONE.bg + ((1 - TONE.bg) * Math.log1p(degreesAboveKnee / TONE.softC)) / hotNorm;
  return Math.min(254, Math.round(255 * p));
}
// pixels: calibrated 16-bit samples. Returns { table, low, knee, top }: table[sample]
// is the palette position (0..255), the rest are samples.
export function toneTable(pixels, metadata) {
  const cal = calibration(metadata);
  if (!cal) throw new Error('Automatic thermal colours require calibrated raw thermal pixels.');
  const cum = new Uint32Array(65537);
  for (const value of pixels) cum[value + 1]++;
  let first = 65535,
    peak = 0;
  for (let i = 0; i < 65536; i++) {
    if (cum[i + 1]) {
      first = Math.min(first, i);
      peak = i;
    }
    cum[i + 1] += cum[i];
  }
  if (!cum[65536]) throw new Error('No display samples.');
  const ambient = snapCount((TONE.ambientC + 273.15 - cal.offset) / cal.scale, TONE.ambientC, cal);
  const backgroundEnd = Math.max(0, Math.min(peak + 1, Math.floor(ambient) + 1));
  const background = cum[backgroundEnd];
  const level = (q) => {
    let i = first;
    while (i < peak && cum[i + 1] < q * background) i++;
    return i;
  };
  const lowLevel = level(TONE.lowQuantile),
    low = Math.min(lowLevel, ambient),
    median = level(0.5),
    degree = 1 / cal.scale,
    span = Math.max(1, Math.round(TONE.windowC * degree)),
    within = (i) => cum[Math.min(backgroundEnd, i + span)] - cum[i];
  let most = 0;
  for (let i = first; i < backgroundEnd; i++) most = Math.max(most, within(i));
  // The background is the majority of the frame. Walk up from its median until density falls away.
  const limit = Math.min(median + TONE.reachC * degree, ambient);
  let knee = median;
  while (knee < peak && knee < limit && within(knee) >= TONE.density * most) knee++;
  knee = Math.min(limit, Math.max(knee, low + Math.max(1, 0.5 * degree)));
  const cold = cum[lowLevel + 1],
    aboveLow = cum[Math.max(0, Math.min(65536, Math.floor(knee) + 1))] - cold;
  const table = new Uint8Array(65536);
  for (let i = Math.max(0, Math.floor(low)); i < table.length; i++) {
    if (i <= knee) {
      const linear = Math.max(0, (i - low) / Math.max(knee - low, Number.EPSILON)),
        equalised = aboveLow > 0 ? Math.max(0, (cum[i + 1] - cold) / aboveLow) : undefined;
      table[i] = backgroundColour(linear, equalised);
    } else table[i] = hotColour((i - knee) * cal.scale);
    if (i > peak && table[i] === 255) {
      table.fill(255, i);
      break;
    }
  }
  return {
    table,
    low,
    knee,
    top: knee + TONE.topC * degree,
    calibration: cal,
  };
}
// Keep a saved curve in Celsius when the detector calibration changes.
export function toneForCalibration(tone, metadata) {
  const from = tone.calibration,
    to = calibration(metadata);
  if (from.scale === to.scale && from.offset === to.offset) return tone;
  const table = new Uint8Array(tone.table.length);
  const convert = (i) =>
    snapCount(
      (i * from.scale + (from.offset - to.offset)) / to.scale,
      i * from.scale + from.offset - 273.15,
      to,
    );
  const low = convert(tone.low),
    knee = convert(tone.knee),
    top = convert(tone.top);
  for (let i = 0; i < table.length; i++) {
    if (i >= top) table[i] = 255;
    else if (i > knee) table[i] = hotColour((i - knee) * to.scale);
    else if (i > low) {
      const count = (i * to.scale + (to.offset - from.offset)) / from.scale;
      // Interpolate up to the knee, even when it lies beyond the saved table.
      const left = Math.min(Math.floor(count), Math.ceil(tone.knee) - 1, table.length - 1);
      const atKnee = left + 1 >= Math.min(tone.knee, table.length);
      const right = atKnee ? tone.knee : left + 1;
      const end = atKnee ? backgroundColour(1) : tone.table[right];
      table[i] = Math.round(
        tone.table[left] + ((count - left) / (right - left)) * (end - tone.table[left]),
      );
    }
  }
  return { table, low, knee, top, calibration: to };
}
function mapped(value, low, high, gamma) {
  const t = Math.max(0, Math.min(1, (value - low) / (high - low)));
  return Math.round(255 * (gamma === 1 ? t : Math.pow(t, gamma)));
}
// tone: a toneTable() result, used in place of the limits and gamma
export function colorize(pixels, name, limits, { gamma = 1, tone = null } = {}) {
  const colors = paletteTable(name),
    rgba = new Uint8ClampedArray(pixels.length * 4);
  if (tone) {
    const split = Math.round(255 * TONE.bg),
      glory = name === 'GloryHot';
    for (let i = 0; i < pixels.length; i++) {
      let p = tone.table[pixels[i]];
      if (glory && pixels[i] <= tone.knee) {
        // the background in grey, colours only above the knee
        rgba[i * 4] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = Math.round((p * 200) / split);
      } else {
        if (glory) p = Math.round((Math.max(0, p - split) * 255) / (255 - split));
        rgba[i * 4] = colors[p * 3];
        rgba[i * 4 + 1] = colors[p * 3 + 1];
        rgba[i * 4 + 2] = colors[p * 3 + 2];
      }
      rgba[i * 4 + 3] = 255;
    }
    return rgba;
  }
  validateLimits(...limits);
  validateGamma(gamma);
  const [low, high] = limits;
  const background = name === 'GloryHot' ? sampleRange(pixels)[0] : low;
  for (let i = 0; i < pixels.length; i++) {
    if (name === 'GloryHot' && pixels[i] <= low) {
      // Keep cool scene structure visible. Low is a real threshold in the
      // source units, independent of gamma and of the upper colour limit.
      const gray = Math.round(
        (mapped(pixels[i], background, Math.max(background + 1, low), gamma) * 200) / 255,
      );
      rgba[i * 4] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = gray;
    } else {
      const p = mapped(pixels[i], low, high, gamma);
      rgba[i * 4] = colors[p * 3];
      rgba[i * 4 + 1] = colors[p * 3 + 1];
      rgba[i * 4 + 2] = colors[p * 3 + 2];
    }
    rgba[i * 4 + 3] = 255;
  }
  return rgba;
}
export function adjustRgba(pixels, limits, { gamma = 1 } = {}) {
  validateLimits(...limits);
  validateGamma(gamma);
  const rgba = new Uint8ClampedArray(pixels.length);
  // Encoded RGB has only 256 possible channel values. Preserve exactly the
  // same curve while avoiding millions of pow/spread calls per video frame.
  const bytes = pixels instanceof Uint8Array || pixels instanceof Uint8ClampedArray;
  const table = new Uint8ClampedArray(256);
  if (bytes) for (let i = 0; i < table.length; i++) table[i] = mapped(i, ...limits, gamma);
  for (let i = 0; i < pixels.length; i += 4) {
    for (let channel = 0; channel < 3; channel++)
      rgba[i + channel] = bytes
        ? table[pixels[i + channel]]
        : mapped(pixels[i + channel], ...limits, gamma);
    rgba[i + 3] = pixels[i + 3];
  }
  return rgba;
}
export function thermalPeaks(pixels, width, height, count = 6) {
  // A local contrast aid. Scores are detector samples, not restored temperatures.
  const candidates = [],
    step = 2;
  for (let y = 7; y < height - 7; y += step)
    for (let x = 7; x < width - 7; x += step) {
      let sum = 0,
        n = 0;
      for (let dy = -6; dy <= 6; dy += 3)
        for (let dx = -6; dx <= 6; dx += 3)
          if (Math.abs(dx) > 2 || Math.abs(dy) > 2) {
            sum += pixels[(y + dy) * width + x + dx];
            n++;
          }
      let best = pixels[y * width + x],
        bx = x,
        by = y;
      for (let dy = -1; dy <= 1; dy++)
        for (let dx = -1; dx <= 1; dx++) {
          const value = pixels[(y + dy) * width + x + dx];
          if (value > best) {
            best = value;
            bx = x + dx;
            by = y + dy;
          }
        }
      const contrast = best - sum / n;
      if (contrast > 0) candidates.push({ x: bx, y: by, value: best, contrast });
    }
  candidates.sort((a, b) => b.contrast - a.contrast);
  const selected = [];
  for (const c of candidates) {
    if (selected.every((p) => Math.hypot(p.x - c.x, p.y - c.y) > 12)) selected.push(c);
    if (selected.length === count) break;
  }
  return selected;
}
// Display rotation mode of a saved review: 'auto', 0 or 180. Reviews saved
// before the automatic mode only recorded a chosen 180.
export function savedRotationMode(saved) {
  if ([0, 180, 'auto'].includes(saved?.rotationMode)) return saved.rotationMode;
  return saved?.rotation === 180 ? 180 : 'auto';
}
// Display rotation in degrees; 'auto' follows the frame's recorded rotation.
export function displayRotation(mode, metadata) {
  if (mode !== 'auto') return mode === 180 ? 180 : 0;
  return metadata?.rotation_deg === 180 ? 180 : 0;
}
export function rawPixel(displayX, displayY, width, height, rotation) {
  const x = Math.floor(displayX),
    y = Math.floor(displayY);
  if (x < 0 || y < 0 || x >= width || y >= height) return null;
  return rotation === 180 ? { x: width - 1 - x, y: height - 1 - y } : { x, y };
}
