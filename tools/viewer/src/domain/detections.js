/**
 * Thermal detections made by the camera, carried in the metadata of raw thermal frames.
 * Each frame repeats the reports of the last two seconds, numbered by seq.
 */
const finite = Number.isFinite;

export const DETECTION_FIRST = 1,
  DETECTION_LOST = 2;

// What tells one report from another that has its number.
const mark = (d) => [d.id, d.flags, d.utc_us, d.image_ms, d.lat, d.lon].join();

function valid(d) {
  return (
    d &&
    Number.isInteger(d.seq) &&
    Number.isInteger(d.id) &&
    finite(d.lat) &&
    finite(d.lon) &&
    Math.abs(d.lat) <= 90 &&
    Math.abs(d.lon) <= 180
  );
}

/** The reports of a frame list, each taken once, in the order they are met. */
export class DetectionLog {
  constructor() {
    this.reset();
  }
  reset(frames = null) {
    this.frames = frames;
    this.scanned = 0;
    this.last = null;
    this.captureUs = null;
    this.reports = [];
    this.seq = 0;
    this.boot = 0;
    this.newest = this.view = null;
    this.ids = new Set();
  }
  restart() {
    this.boot++;
    this.seq = 0;
    this.ids.clear();
  }
  /** Take in the frames added since the last call; frames only ever grow at the end. */
  scan(frames) {
    if (
      frames !== this.frames ||
      frames.length < this.scanned ||
      (this.scanned && frames[this.scanned - 1] !== this.last)
    )
      this.reset(frames);
    const before = this.reports.length;
    for (; this.scanned < frames.length; this.scanned++) {
      const frame = frames[this.scanned],
        captureUs = frame.thermalMetadata?.capture_monotonic_us,
        list = frame.thermalMetadata?.detections;
      if (finite(captureUs)) {
        if (this.captureUs !== null && captureUs < this.captureUs) this.restart();
        this.captureUs = captureUs;
      }
      if (!Array.isArray(list)) continue;
      const found = list.filter(valid);
      if (!found.length) continue;
      // Numbering that starts again is a camera that restarted: its object IDs do too. So is
      // the last number met again on another report.
      const newest = found[found.length - 1],
        reused = found.some((d) => d.seq === this.seq && mark(d) !== this.newest);
      if (newest.seq < this.seq || reused) this.restart();
      for (const d of found) {
        if (d.seq <= this.seq) continue;
        // and so is a first report of an object already known: an ID has only one
        if (d.flags & DETECTION_FIRST && this.ids.has(d.id)) this.restart();
        this.ids.add(d.id);
        this.seq = d.seq;
        this.newest = mark(d);
        this.reports.push({ ...d, pts: frame.pts, boot: this.boot, frameId: frame.id });
      }
    }
    if (frames.length) this.last = frames[frames.length - 1];
    return this.reports.length !== before;
  }
  /** The objects reported up to a time in the recording, each as last reported. */
  at(pts) {
    // reports are in time order: the same number of them in view is the same answer
    let count = 0,
      end = this.reports.length;
    while (count < end) {
      const mid = (count + end) >>> 1;
      if (this.reports[mid].pts <= pts) count = mid + 1;
      else end = mid;
    }
    // playing forward adds the reports that have come into view; a seek back starts again
    if (!this.view || count < this.view.count)
      this.view = { count: 0, objects: [], known: new Map() };
    const view = this.view;
    if (count === view.count) return view.objects;
    for (; view.count < count; view.count++) {
      const r = this.reports[view.count],
        key = `${r.boot}:${r.id}`,
        known = view.known.get(key);
      view.known.set(key, {
        key,
        id: r.id,
        lat: r.lat,
        lon: r.lon,
        altMsl: finite(r.alt_m) ? r.alt_m : null,
        peakC: finite(r.peak_c) ? r.peak_c : null,
        lost: !!(r.flags & DETECTION_LOST),
        firstPts: known?.firstPts ?? r.pts,
        lastPts: r.pts,
        reports: (known?.reports ?? 0) + 1,
      });
    }
    view.objects = [...view.known.values()];
    return view.objects;
  }
}

export function detectionLabel(object) {
  return `D${object.id}${finite(object.peakC) ? ` ${object.peakC.toFixed(0)} °C` : ''}${object.lost ? ' (lost)' : ''}`;
}
