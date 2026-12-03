// The automatic colours of a thermal view. The palette is split at BG: its lower part shows
// the view's own background (ground, canopy), from its cold end up to the "knee", the
// temperature where the background's histogram runs out. Its upper part is a fixed log scale
// of degrees above the knee, so the top colour is reached only by a real heat source.

export const TONE = {
  BG: 0.6, // share of the palette given to the background
  EQ: 0.5, // background: blend of linear (0) and equalised (1)
  LOW_Q: 0.005, // quantile shown as the coldest colour
  DENS: 0.002, // knee: pixel density, as a fraction of the peak density
  WIN_C: 1.0, // window the density is measured over, °C
  SOFT_C: 3.0, // softness of the log scale above the knee, °C
  TOP_C: 30.0, // °C above the knee that reach the top colour
  REACH_C: 20, // the knee is at most this far above the median, °C
  AMBIENT_C: 80, // nothing hotter than this is background
};

// temps: temperatures of the view's pixels, sorted (a sample will do); peak: the hottest.
// Returns {table, t0, span, lowC, kneeC, topC}: table[g] is the palette position (0..255) of
// the temperature t0 + (g / (n - 1))^2 * span, the levels being closer together when cold.
// Its endpoints are Low and High so linear filtering preserves both colours.
export function toneCurve(temps, peak, n = 512) {
  let background = 0;
  while (background < temps.length && temps[background] <= TONE.AMBIENT_C) background++;
  // Anchor the texture at the sampled Low so filtering maps every tie to zero.
  const t0 = background ? temps[Math.ceil(TONE.LOW_Q * background) - 1] : TONE.AMBIENT_C;
  const histSpan = Math.max(Math.min(peak, TONE.AMBIENT_C) - t0, 0.1) + TONE.TOP_C + 2;
  const T = new Float64Array(n);
  for (let g = 0; g < n; g++) T[g] = t0 + (g / (n - 1)) ** 2 * histSpan;
  const hist = new Float64Array(n);
  const bin = (t) => Math.min(n - 1, Math.round(Math.sqrt(Math.max(t - t0, 0) / histSpan) * (n - 1)));
  for (let i = 0; i < background; i++) hist[bin(temps[i])]++;
  // cum[g]: pixels below level g; edge[g]: the cold edge of level g
  const cum = new Float64Array(n + 1);
  const edge = new Float64Array(n + 1);
  for (let g = 0; g < n; g++) {
    cum[g + 1] = cum[g] + hist[g];
    edge[g] = g ? (T[g] + T[g - 1]) / 2 : T[0];
  }
  edge[n] = T[n - 1];
  const level = (q) => {
    let g = 0;
    while (g < n - 1 && cum[g + 1] < q * background) g++;
    return g;
  };
  const low = t0;
  // pixels per degree in the window above each level
  const dens = new Float64Array(n);
  let most = 0;
  for (let g = 0, j = 1; g < n; g++) {
    if (j <= g) j = g + 1;
    while (j < n && edge[j] < T[g] + TONE.WIN_C) j++;
    dens[g] = (cum[j] - cum[g]) / Math.max(edge[j] - edge[g], 1e-6);
    if (dens[g] > most) most = dens[g];
  }
  // The background is the majority of the frame. Walk up from its median until density falls away.
  let k = level(0.5);
  const limit = Math.min(T[k] + TONE.REACH_C, TONE.AMBIENT_C);
  while (k < n - 1 && T[k] < limit && dens[k] >= TONE.DENS * most) k++;
  const knee = Math.min(limit, Math.max(T[k], low + 0.5));
  while (k > 0 && T[k] > knee) k--;
  while (k < n - 1 && T[k + 1] <= knee) k++;
  const cold = cum[1];
  const aboveLow = cum[k + 1] - cold;
  const norm = Math.log1p(TONE.TOP_C / TONE.SOFT_C);
  const topC = knee + TONE.TOP_C;
  const span = topC - t0;
  const table = new Uint8Array(n);
  for (let g = 0; g < n - 1; g++) {
    const t = t0 + (g / (n - 1)) ** 2 * span;
    let p;
    if (t <= knee) {
      const lin = Math.max(0, Math.min(1, (t - low) / Math.max(knee - low, Number.EPSILON)));
      const eq = aboveLow > 0 ? Math.max(0, (cum[Math.min(k, bin(t)) + 1] - cold) / aboveLow) : lin;
      p = TONE.BG * ((1 - TONE.EQ) * lin + TONE.EQ * eq);
    } else {
      p = TONE.BG + (1 - TONE.BG) * (Math.log1p((t - knee) / TONE.SOFT_C) / norm);
    }
    // the top colour only at TOP_C and above
    table[g] = Math.min(254, Math.round(p * 255));
  }
  table[n - 1] = 255;
  return { table, t0, span, lowC: low, kneeC: knee, topC };
}

export function manualLow(tone, glory) {
  return glory ? tone.kneeC : tone.lowC;
}
