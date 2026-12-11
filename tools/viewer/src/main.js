import './ui/style.css';
import { layout } from './ui/layout.js';
import { ThermalWorkbench } from './ui/thermal-workbench.js';
import { VideoViewport } from './ui/video-viewport.js';
import { ProjectionScheduler } from './ui/projection-scheduler.js';
import { SplatPanel } from './ui/splat-panel.js';
import { InsetView, STALE_SECONDS } from './ui/inset-view.js';
import { DetectionLog, detectionLabel } from './domain/detections.js';
import { draggableInset } from './ui/inset-drag.js';
import { sourceKind, splatUnavailable, timingCorrected } from './domain/splat-request.js';
import { measureText } from './domain/measure.js';
import { projectionPose } from './domain/projection-pose.js';
import {
  applyCalibration,
  parseCalibration,
  reviewCalibration,
  thermalSource,
} from './domain/calibration.js';
import { videoInformation, metadataJSON } from './domain/video-info.js';
import { LocalSource } from './media/local-source.js';
import { LiveSource, parseLiveUrl } from './media/live-source.js';
import {
  downloadFile,
  handOver,
  parseRemoteUrl,
  remoteName,
  reviewKey,
  VIDEO_EXTENSIONS,
  LOG_EXTENSIONS,
} from './media/remote-file.js';
import { FrameDecoder } from './media/native-decoder.js';
import { selectLogAt } from './domain/flight-log.js';
import { ReviewMap } from './map/map-view.js';
import { imageryNeedsKey } from './map/map-config.js';
import { trackTemperatureColor, TRACK_TEMPERATURE_STOPS } from './domain/video-track.js';
import { thermalMarker, rawThermalSample, pairedRecord } from './domain/thermal-marker.js';
import { ElevationModel, validPose } from './domain/geometry.js';
import {
  PoseTimeline,
  correctedUtc,
  validateTiePoints,
  frameAt,
  frameAfterTrackSwitch,
  utcText,
  finite,
  rebaseReviewTime,
} from './domain/time.js';
import {
  calibration,
  celsius,
  stretch,
  colorize,
  adjustRgba,
  toneTable,
  toneForCalibration,
  sampleRange,
  thermalPeaks,
  rawPixel,
  savedRotationMode,
  displayRotation,
} from './domain/thermal.js';

document.querySelector('#app').innerHTML = layout();
document.querySelector('link[rel="icon"]').href = document.querySelector('.brand-mark').src;
const $ = (id) => document.getElementById(id);
const elevation = new ElevationModel(),
  poseTimeline = new PoseTimeline();
const state = {
  source: null,
  file: null,
  sourceUrl: null,
  live: null,
  decoder: null,
  frames: [],
  frame: null,
  presentedFrame: null,
  pendingFrame: null,
  decoded: null,
  decoding: false,
  number: 0,
  origin: 0,
  pendingReviewSave: false,
  playing: false,
  playEpoch: 0,
  closed: false,
  generation: 0,
  seekGeneration: 0,
  controller: null,
  dirtyPose: true,
  projectionYawSeconds: 2,
  findings: [],
  peaks: [],
  cursor: null, // the pixel inspected: the pointer's while it is over the image, else pinned
  pinned: null, // the pixel chosen with a click, the X/Y fields, a peak or a finding
  pins: 0, // counts choices, so a finding still seeking does not undo a later one
  videoPointerInside: false,
  image: null,
  contrastUnits: null,
  contrastMode: 'auto',
  validDisplay: null,
  offset: 0,
  anchors: [],
  rotation: 0,
  rotationMode: 'auto', // 'auto' follows the recorded rotation, else 0 or 180
  fovOverride: null,
  calibration: null,
  indexed: false,
  indexPercent: 0,
  indexFailed: false,
  indexError: null,
  requestedNumber: null,
  requestedFrameId: null,
  initialFrameId: null,
  warnings: [],
  timeQuality: null,
  log: null,
  visibleLog: null,
  logRenderKey: null,
  logWorker: null,
  lastTrack: 0,
  renderMs: 0,
  config: { ...window.VIEWER_CONFIG },
};
let map = null;
let terrainRefresh = null;
let videoInfoRefresh = null;
let projectedFootprint = null;
const projectionScheduler = new ProjectionScheduler(renderVideoProjection, { onError: error });
function refreshVideoInformation() {
  const report = videoInformation(state, alignedRecord());
  $('video-info-index-note').textContent = state.indexFailed
    ? 'Indexing stopped early. Counts, rates and coverage describe the available prefix.'
    : state.indexed
      ? 'Rates and telemetry coverage describe the indexed video. File timestamps and recorded telemetry UTC are separate.'
      : 'Indexing is in progress. Counts, rates and coverage update as more frames become available.';
  $('video-info-content').replaceChildren(
    ...report.sections.map(({ title, rows }) => {
      const section = document.createElement('section'),
        heading = document.createElement('h3'),
        list = document.createElement('dl');
      heading.textContent = title;
      for (const [label, value] of rows) {
        const term = document.createElement('dt'),
          detail = document.createElement('dd');
        term.textContent = label;
        detail.textContent = value;
        list.append(term, detail);
      }
      section.append(heading, list);
      return section;
    }),
  );
  $('video-info-json').textContent = metadataJSON(report.raw);
}
function queueVideoInformation() {
  if (!$('video-info-dialog').open || videoInfoRefresh !== null) return;
  videoInfoRefresh = setTimeout(
    () => {
      videoInfoRefresh = null;
      if (!state.closed && $('video-info-dialog').open) refreshVideoInformation();
    },
    liveNow() ? 1000 : 250,
  );
}
function terrainChanged() {
  if (terrainRefresh !== null) return;
  terrainRefresh = setTimeout(() => {
    terrainRefresh = null;
    if (state.closed) return;
    updateTelemetry();
    if (state.log) refreshLog(true);
    splatPanel.terrainChanged();
    // a measured point's height may have just loaded
    if (map?.measurePoints.length) map.drawMeasure();
  }, 60);
}
// errors are kept per source so a log failure survives the video opening, and vice versa
const errors = new Map();
function showErrors() {
  $('error-text').textContent = [...errors.values()].join('\n');
  $('error-banner').hidden = !errors.size;
}
function error(value, source = 'video') {
  errors.set(source, value?.message || String(value));
  showErrors();
  console.error(value);
}
function clearErrors(keep = null) {
  for (const source of errors.keys()) if (source !== keep) errors.delete(source);
  showErrors();
}
function status(text) {
  $('status').textContent = text;
}
function decoderStatus(text) {
  $('decoder-status').textContent = text;
}
try {
  map = new ReviewMap(
    $('map'),
    error,
    terrainChanged,
    seekFromTrack,
    (point) => {
      const text = point
        ? finite(point.heightAmslM)
          ? `Terrain height: ${point.heightAmslM.toFixed(1)} m AMSL`
          : `Terrain height: — · ${point.reason}`
        : 'Terrain height: — · move pointer over map';
      if ($('map-terrain-height').textContent !== text) $('map-terrain-height').textContent = text;
    },
    mapClicked,
  );
  elevation.terrain = map.terrain;
  map
    .configure(state.config)
    .then((applied) => {
      if (applied) {
        state.config = { ...map.configuration };
        syncMapTiles();
        updateTelemetry();
      }
    })
    .catch((e) => {
      state.config = { ...map.configuration };
      syncMapTiles();
      error(e);
    });
} catch (e) {
  error(new Error(`Map unavailable: ${e.message}. Video review remains available.`));
}
const storage = {
  get(key, fallback) {
    try {
      return JSON.parse(localStorage.getItem(key)) ?? fallback;
    } catch {
      return fallback;
    }
  },
  set(key, value) {
    try {
      localStorage.setItem(key, JSON.stringify(value));
    } catch {
      status('Browser storage unavailable; export findings before closing.');
    }
  },
};
const thermalWorkbench = new ThermalWorkbench($('thermal-analysis'), {
  onOverlayChange: paint,
  onChange: () => {
    if (state.decoded) {
      if (!thermalWorkbench.result && state.peaks.some((p) => p.analysis)) {
        state.peaks = [];
        renderPeaks();
      }
      syncContrastControls();
      renderImageSafely();
    }
  },
  onPendingChange: () => {
    presentUndrawnFrame();
    syncMarkFinding();
  },
  onCandidates: (candidates) => {
    state.peaks = candidates;
    paint();
    renderPeaks();
  },
  pause,
  cursor: () => state.cursor,
  playing: () => state.playing,
  loading: () => state.decoding,
  preferences: storage.get('apcg.thermalAnalysis.settings', {}),
  onPreferences: (preferences) => storage.set('apcg.thermalAnalysis.settings', preferences),
});
const videoViewport = new VideoViewport($('video-stage'), $('video-canvas'));
function syncFrameNavigation() {
  const available = !!state.decoder && !!state.frames.length;
  $('frame-input').disabled = $('frame-go').disabled = !available;
  $('frame-input').max = state.frames.length || 1;
  if (document.activeElement !== $('frame-input'))
    $('frame-input').value = state.frame ? state.number + 1 : '';
  $('frame-number').textContent = state.frame
    ? `Frame ${(state.number + 1).toLocaleString()} / ${state.frames.length.toLocaleString()}${state.indexFailed ? ' · incomplete recording' : state.indexed ? '' : '+'}`
    : 'Frame —';
}
function fileKey(trackId = state.source?.selectedTrackId) {
  // a live recording grows and is renamed when it ends; its stream and start identify it
  // Findings hold a pixel and a time of one track's pictures, so in a recording with video
  // and thermal each track has its own review.
  const { thermal, video } = trackKinds(),
    track = thermal && video ? `:track${trackId}` : '';
  if (state.live) return `fire-review:live:${state.live.url}:${state.live.started}${track}`;
  return reviewKey(state.file, state.sourceUrl);
}
function setCalibration(c) {
  state.calibration = c;
  $('calibration-clear').hidden = !c;
  $('calibration-status').textContent = c
    ? Object.entries(c.lenses)
        .map(
          ([name, lens]) =>
            `${name}: roll ${lens.trimDeg[0].toFixed(2)}°, tilt ${lens.trimDeg[1].toFixed(2)}°, pan ${lens.trimDeg[2].toFixed(2)}°, focal ×${lens.focalScale.toFixed(4)}${lens.status === 'ok' ? '' : ` (caution: ${lens.reasons.join('; ') || 'see file'})`}`,
        )
        .join('. ') + '.'
    : 'No calibration loaded.';
}
function nameOf(record, key) {
  const value = record?.[key];
  return finite(value) ? value.toFixed(2) : '—';
}
// The FOV override is a setting of the track on show: the thermal inset's frames keep theirs.
function fovOverrideFor(frame) {
  return frame?.thermalMetadata && inset.source ? null : state.fovOverride;
}
function currentRecord(frame = state.frame) {
  if (!frame?.telemetry) return null;
  const recordedFov = frame.thermalMetadata
      ? frame.thermalMetadata.hfov_deg
      : frame.telemetry.hfov_deg,
    override = fovOverrideFor(frame);
  return {
    ...frame.telemetry,
    hfov_deg:
      override ??
      (finite(recordedFov) && recordedFov > 0 && recordedFov < 179 ? recordedFov : null),
    hfov_source:
      override !== null
        ? 'user override'
        : frame.thermalMetadata
          ? 'thermal metadata'
          : 'video telemetry',
  };
}
// The pose and field of view used for projection: the camera calibration file, when one is
// loaded, is applied last so it also covers poses taken from the aligned timeline.
function calibrated(record, frame) {
  return applyCalibration(record, state.calibration, thermalSource(frame, state.file?.name), {
    fovOverridden: fovOverrideFor(frame) !== null,
  });
}
// A pose from another frame keeps that frame's calibration state; the field of view is the displayed frame's.
function calibratedPose(pose, frame) {
  const view = calibrated(currentRecord(frame), frame);
  return { ...calibrated(pose, frame), hfov_deg: view.hfov_deg, hfov_source: view.hfov_source };
}
// The poses of the track a frame is of. The inset's thermal frames carry the thermal lens,
// so they have a timeline of their own beside the one of the frames on show.
const insetPoses = { timeline: new PoseTimeline(), frames: null, count: 0, last: null };
function timelineFor(frame) {
  const frames = inset.source?.frames;
  if (!frames && insetPoses.frames) {
    // the inset has gone: its poses are not kept
    insetPoses.timeline.rebuild([]);
    Object.assign(insetPoses, { frames: null, count: 0, last: null });
  }
  if (!frames || !frame?.thermalMetadata) {
    if (state.dirtyPose) {
      poseTimeline.rebuild(state.frames);
      state.dirtyPose = false;
    }
    return poseTimeline;
  }
  const t = insetPoses;
  let current =
    t.frames === frames && frames.length >= t.count && (!t.count || frames[t.count - 1] === t.last);
  if (current && frames.length > t.count) current = !!t.timeline.extend(frames.slice(t.count));
  if (!current) t.timeline.rebuild(frames);
  Object.assign(t, { frames, count: frames.length, last: frames[frames.length - 1] ?? null });
  return t.timeline;
}
function alignedRecord(frame = state.frame, raw = false) {
  const record = currentRecord(frame);
  if (!record) return null;
  if (state.offset === 0 && !state.anchors.length) return raw ? record : calibrated(record, frame);
  const seconds = frame.pts - state.origin,
    utc = correctedUtc(seconds, record.utc_us, state.offset, state.anchors);
  const result = timelineFor(frame)
    .scope(frame.epoch)
    .at(utc, record, state.offset === 0 && !state.anchors.length);
  if (!result) return null;
  return raw
    ? { ...result, hfov_deg: record.hfov_deg, hfov_source: record.hfov_source }
    : calibratedPose(result, frame);
}
// The smoother refits yaw from the raw timeline, so the calibration goes on after it.
function projectedRecord(frame = state.frame) {
  const record = alignedRecord(frame, true);
  const smoothed = projectionPose(
    record,
    timelineFor(frame).scope(frame?.epoch),
    state.projectionYawSeconds,
  );
  return smoothed && calibratedPose(smoothed, frame);
}
// What the camera detected, from the thermal frames' metadata, as of the frame on screen.
const detectionLog = new DetectionLog();
let detectionsShown = null;
function updateDetections() {
  if (!map || !state.frame) return;
  const { thermal, video } = trackKinds(),
    frames = thermal && video ? state.source.framesOf(thermal.id) : state.frames;
  detectionLog.scan(frames);
  $('legend-detection').hidden = !detectionLog.reports.length;
  // the same list as last time until another report comes into view
  const objects = detectionLog.at(state.frame.pts);
  if (objects === detectionsShown) return;
  detectionsShown = objects;
  map.setDetections(objects.map((o) => ({ ...o, label: detectionLabel(o) })));
}
function updateVideoTrack() {
  if (!map) return;
  if (splatPanel.active) return splatPanel.poseChanged();
  const generation = state.generation,
    live = liveNow();
  // a live track is replaced about once a second; keep the old one clickable meanwhile
  if (!live) $('map-track-hint').textContent = 'Updating video track…';
  const pending = map.setVideoTrack(state.frames, (frame) => alignedRecord(frame), {
    keepPicking: live,
  });
  const controller = map.trackController;
  return pending
    .then((applied) => {
      if (!applied || generation !== state.generation || controller !== map.trackController) return;
      $('map-track-hint').textContent = map.trackLimited
        ? 'Track simplified; click visible segments to seek'
        : 'Click the video track to seek';
      updateTrackLegend();
    })
    .catch(error);
}
function updateTrackLegend() {
  const range = map?.trackTemperatureRange;
  $('map-temperature-legend').hidden = !range;
  if (!range) return;
  $('map-temperature-low').textContent = `${range.min.toFixed(1)} °C`;
  $('map-temperature-high').textContent = `${range.max.toFixed(1)} °C`;
  const stops = TRACK_TEMPERATURE_STOPS.map((_, i, a) => {
    const rgb = trackTemperatureColor(
      range.min + ((range.max - range.min) * i) / (a.length - 1),
      range,
    );
    return `rgb(${rgb.join(',')})`;
  });
  $('map-temperature-scale').style.background = `linear-gradient(to right, ${stops.join(',')})`;
  $('map-temperature-missing').hidden = !map.videoTrack.some((p) => p.tmaxC === null);
}
async function seekFromTrack(pts) {
  if (!finite(pts) || !state.frames.length) return;
  pause();
  let number = frameAt(state.frames, pts - state.origin, state.origin);
  if (
    state.frames[number + 1] &&
    Math.abs(state.frames[number + 1].pts - pts) < Math.abs(state.frames[number].pts - pts)
  )
    number++;
  const generation = state.generation,
    frameId = state.frames[number].id;
  await showFrame(number);
  if (generation === state.generation && state.frame?.id === frameId)
    status(`Video track · ${clock(state.frame.pts - state.origin)}`);
}
function field(name, value) {
  const dt = document.createElement('dt'),
    dd = document.createElement('dd');
  dt.textContent = name;
  dd.textContent = value;
  return [dt, dd];
}
function clock(seconds) {
  if (!finite(seconds) || seconds < 0) return '00:00.000';
  const h = Math.floor(seconds / 3600),
    m = Math.floor(seconds / 60) % 60,
    s = (seconds % 60).toFixed(3).padStart(6, '0');
  return `${h ? `${h}:` : ''}${String(m).padStart(2, '0')}:${s}`;
}
function frameDuration(frame) {
  return finite(frame?.duration) && frame.duration > 0
    ? frame.duration
    : state.frames[1]
      ? Math.max(0.001, state.frames[1].pts - state.frames[0].pts)
      : 1 / 30;
}
function extent() {
  const last = state.frames.at(-1);
  return last ? last.pts - state.origin + frameDuration(last) : 0;
}
function videoIndexSummary() {
  const format = state.source?.format?.toUpperCase() || 'VIDEO';
  const percent = liveNow()
    ? 'LIVE · '
    : !state.indexed || state.indexFailed
      ? `${state.indexPercent}% · `
      : '';
  $('video-format').textContent =
    `${format} · ${percent}${state.frames.length.toLocaleString()} frames${state.indexFailed ? ' · incomplete' : ''}`;
  queueVideoInformation();
}
function progress(batch) {
  const p = batch.progress || {};
  const total = p.fileSize || p.totalBytes || state.file?.size || 1;
  // Readers skip compressed payloads and may reread cached metadata. Their
  // cumulative I/O byte count is not the position reached through the file.
  const position = finite(p.position) ? p.position : finite(p.bytesRead) ? p.bytesRead : 0;
  state.indexPercent = Math.max(
    state.indexPercent,
    Math.min(99, Math.max(0, Math.floor((position / total) * 100))),
  );
  $('index-progress').hidden = false;
  $('index-progress').value = state.indexPercent;
}
function inspectClockLabels(frames) {
  const warn = (text) => {
    if (!state.warnings.includes(text)) state.warnings.push(text);
  };
  for (const frame of [...frames].sort((a, b) => a.pts - b.pts)) {
    const utc = frame.telemetry?.utc_us;
    if (!finite(utc)) continue;
    const old = state.timeQuality;
    if (old && frame.pts <= old.pts) continue;
    if (old && utc < old.utc) warn('Recorded UTC moves backwards; check time alignment');
    const since = old && utc === old.utc ? old.since : frame.pts;
    if (frame.pts - since > 1.5)
      warn('UTC labels repeat across multiple playback seconds; time anchors may be needed');
    state.timeQuality = { pts: frame.pts, utc, since };
  }
}
function saveReview({ switching = false } = {}) {
  if (!state.file) return;
  state.pendingReviewSave = !finite(state.origin);
  if (state.pendingReviewSave && !switching) return;
  const review = {
    schema: 'fire.review.session.v1',
    findings: state.findings,
    offset: state.offset,
    anchors: state.anchors,
    rotation: state.rotation,
    rotationMode: state.rotationMode,
    fovOverride: state.fovOverride,
    calibration: reviewCalibration(state.calibration),
    timelineVersion: 2,
    timelineOrigin: state.origin,
  };
  // kept here too: a View change reads it back, and storage may be full
  state.live?.reviews.set(fileKey(), review);
  if (!state.pendingReviewSave) storage.set(fileKey(), review);
}
function pause() {
  state.playEpoch++;
  if (state.resuming) state.resuming.playing = state.resuming.following = false;
  state.playing = false;
  if (state.live) state.live.following = false;
  syncLive();
  $('play').textContent = 'Play';
  $('play').setAttribute('aria-label', 'Play video');
  thermalWorkbench.activity();
  const generation = state.generation,
    epoch = state.playEpoch;
  queueMicrotask(() => {
    if (
      !state.playing &&
      !state.decoding &&
      !state.closed &&
      generation === state.generation &&
      epoch === state.playEpoch
    ) {
      thermalWorkbench.paused();
      updateVideoProjection();
    }
  });
}
// Live streams: state.live = {url, password, started, following, bytes, finalised}.
// The recording is live until End live (or a terminal error) makes it an indexed file.
const liveNow = () => !!state.live && !state.indexed;
const liveTrack = { timer: null, busy: false, wanted: false, ended: 0, ms: 0 };
// One track build at a time, no more often than each second or four times the last build.
function queueLiveTrack() {
  if (liveTrack.busy || liveTrack.timer !== null) {
    liveTrack.wanted = true;
    return;
  }
  const wait = Math.max(1000, 4 * liveTrack.ms) - (performance.now() - liveTrack.ended);
  liveTrack.timer = setTimeout(
    async () => {
      liveTrack.timer = null;
      liveTrack.busy = true;
      liveTrack.wanted = false;
      const started = performance.now();
      try {
        await updateVideoTrack();
      } finally {
        liveTrack.busy = false;
        liveTrack.ended = performance.now();
        liveTrack.ms = liveTrack.ended - started;
        // an ended recording too: a View change hands its frames over again
        if (liveTrack.wanted && state.live) queueLiveTrack();
      }
    },
    Math.max(0, wait),
  );
}
function syncLive() {
  const live = state.live,
    source = live && state.source;
  $('live-bar').hidden = !live;
  if (!live || !source) return;
  const now = liveNow(),
    newest = state.frames.at(-1),
    following = now && live.following && state.playing,
    behind = newest && state.frame ? newest.pts - state.frame.pts : 0,
    go = $('go-live');
  go.hidden = !now;
  go.classList.toggle('on-air', following && source.state === 'live');
  go.textContent = following ? '● LIVE' : `Go live${behind >= 1 ? ' · −' + clock(behind) : ''}`;
  go.title = following ? 'Showing the newest frame' : 'Jump to the newest frame';
  $('live-end').hidden = !now;
  // the track on show may be empty when the other is not
  $('live-save').disabled = !state.frames.length && !source.frameCount;
  const parts = [];
  if (!now) {
    parts.push('Live ended');
    if (!source.frames.length && source.frameCount)
      parts.push('No frames in this view; choose another');
  } else if (source.state === 'live') parts.push(`Live from ${live.url.host}`);
  else
    parts.push(
      { connecting: 'Connecting', waiting: 'Waiting for the camera', reconnecting: 'Reconnecting' }[
        source.state
      ] || source.state,
    );
  if (now && state.resuming && !state.frame) {
    const thermal = source.selectedTrackId === trackKinds().thermal?.id;
    parts.push(thermal ? 'Waiting for a thermal frame' : 'Waiting for an RGB frame');
  }
  if (now && source.detail) parts.push(source.detail);
  parts.push(`${((live.bytes || 0) / 1e6).toFixed(1)} MB received`);
  if (now && newest) {
    const quiet = (Date.now() - newest.received) / 1000,
      lag = (Date.now() - newest.telemetry?.utc_us / 1000) / 1000;
    if (quiet > 3) parts.push(`no frame for ${Math.round(quiet)} s`);
    // only meaningful if the camera's clock is set
    else if (Math.abs(lag) < 3600) parts.push(`camera clock ${lag.toFixed(1)} s behind this one`);
  }
  if (source.persistent === false) parts.push('kept in memory (no browser file storage)');
  $('live-status').textContent = parts.join(' · ');
  // the footer is shared with other feedback: only a change of connection state goes there
  const connection = now ? `${source.state}|${source.detail || ''}` : '';
  if (now && connection !== syncLive.connection) status(parts.join(' · '));
  syncLive.connection = connection;
  videoIndexSummary();
}
setInterval(() => {
  if (liveNow()) syncLive();
}, 1000);
function openLive(text, password = null) {
  let parsed;
  try {
    parsed = parseLiveUrl(text, location.href);
  } catch (e) {
    error(e);
    return;
  }
  cancelDownload('video');
  const live = {
    url: parsed.url,
    password: password || null,
    started: Date.now(),
    following: true,
    bytes: 0,
    finalised: false,
    reviews: new Map(),
    displays: new Map(),
  };
  // name and time are set from the source; size stays 0 while the recording grows
  const promise = openVideo(
    { name: 'live', size: 0, lastModified: 0, type: 'video/x-matroska' },
    null,
    live,
  );
  releaseOwned('video');
  return promise.catch(error);
}
function goLive() {
  if (!liveNow()) return;
  state.live.following = true;
  if (!state.playing && !(state.resuming && !state.frame)) play();
  syncLive();
}
// Stops receiving and turns what was recorded into an ordinary indexed recording.
async function endLive() {
  const live = state.live,
    own = state.generation;
  if (!live || live.finalised) return;
  live.finalised = true;
  live.following = false;
  // a View change still showing its first picture does not start playing again
  if (state.resuming) state.resuming.playing = state.resuming.following = false;
  let file = null;
  try {
    file = await state.source.end();
  } catch (e) {
    if (own === state.generation) error(e);
  }
  if (own !== state.generation) return;
  // the track on show may be empty when the other is not
  if (file && (state.frames.length || state.source.frameCount)) state.file = file;
  state.indexed = true;
  $('index-progress').hidden = true;
  updateVideoTrack();
  $('seek').max = extent();
  $('duration').textContent = clock(extent());
  syncFrameNavigation();
  syncSplatButton();
  syncLive();
  status(
    `Live ended · ${state.source.frameCount.toLocaleString()} frames recorded · ${state.frames.length ? 'ready for review' : state.source.frameCount ? 'none of this view; choose another' : 'nothing was received'}`,
  );
  applyTrackMode();
}
async function saveLive() {
  try {
    const file = state.file instanceof File ? state.file : await state.source.snapshot(),
      url = URL.createObjectURL(file),
      a = document.createElement('a');
    a.href = url;
    a.download = file.name;
    a.click();
    setTimeout(() => URL.revokeObjectURL(url), 600000);
  } catch (e) {
    error(e);
  }
}
// A recording with RGB video and raw thermal: which is shown, and whether thermal is inset.
const inset = new InsetView($('thermal-inset'), {
  onError: (e) => status(`Thermal inset: ${e.message}`),
  onDraw: () => {
    if (projectsThermal()) updateVideoProjection();
  },
  // the hot spot on the video is of the inset's frame
  onFrameChange: () => {
    const record = thermalRecord(),
      marker = hotSpot(record);
    if (state.thermalMarker) paint(marker);
    updateHotSpotRows(record, marker);
  },
});
// With thermal inset in the video, the map can take either picture.
function projectsThermal() {
  return !!inset.source && $('map-project-track').value === 'thermal';
}
// The picture projected onto the map, with the frame it is of.
function projected() {
  if (!projectsThermal()) return { image: state.image, frame: state.frame, decoded: state.decoded };
  return { image: inset.image, frame: inset.shown, decoded: inset.decoded };
}
function trackKinds(source = state.source) {
  const tracks = source?.framesOf ? source.tracks : [];
  return {
    thermal: tracks.find((t) => t.codec === 'ffv1'),
    video: tracks.find((t) => t.codec !== 'ffv1'),
  };
}
function savedCalibration(saved) {
  try {
    return saved.calibration ? parseCalibration(saved.calibration) : null;
  } catch {
    return null;
  }
}
function syncInset() {
  const source = state.source,
    { thermal, video } = trackKinds(),
    both = !!(thermal && video);
  $('track-mode-label').hidden = !both;
  const before = inset.source;
  const want = both && $('track-mode').value === 'pip' && source.selectedTrackId === video.id;
  if (!want) {
    if (inset.source) {
      inset.setSource(null, null);
      refreshHotSpot();
    }
  } else if (inset.source?.owner !== source) {
    const key = fileKey(thermal.id),
      saved = state.live.reviews.get(key) ?? storage.get(key, {}),
      fov = saved.fovOverride;
    inset.setSource(state.file, {
      owner: source,
      rotationMode: savedRotationMode(saved),
      // the thermal track's own FOV override and calibration place the hot spot
      fovOverride: finite(fov) && fov > 0 && fov < 179 ? fov : null,
      calibration: savedCalibration(saved),
      tracks: source.tracks,
      frames: source.framesOf(thermal.id),
      format: source.format,
      readPacket: (frame, options) => source.readPacket(frame, options),
    });
  }
  $('map-project-track-label').hidden = !inset.source;
  updateInset();
  if (inset.source !== before) updateVideoProjection();
}
// The palette for a video (not thermal) picture. In a recording that has raw thermal as
// well, the Palette control is for the thermal picture and the video keeps its colours.
function videoPalette() {
  const { thermal, video } = trackKinds();
  return thermal && video ? 'Original' : $('palette').value;
}
function updateInset() {
  if (!inset.source || !state.frame) return;
  const palette = $('palette').value;
  inset.update(state.frame, palette === 'Original' ? 'White hot' : palette, (metadata) =>
    displayRotation(inset.source.rotationMode, metadata),
  );
}
// Shows the track the View control asks for, at the time now on screen.
function applyTrackMode() {
  const { thermal, video } = trackKinds();
  if (!thermal || !video) return syncInset();
  const want = ($('track-mode').value === 'thermal' ? thermal : video).id,
    source = state.source;
  // End live also releases a switch waiting for a frame from the final epoch.
  const wasWaiting =
    state.indexed && state.resuming && !state.resuming.indexed && state.initialFrameId === null;
  if (source.selectedTrackId === want && !wasWaiting) return syncInset();
  // endLive applies the selected view once the recording is ready.
  if (state.live?.finalised && !state.indexed) return;
  // Switching tracks can show an earlier frame. Keep seeking from the original playhead.
  const before = state.frame ? null : state.resuming,
    position = (state.live.viewPosition ??= state.frame) ?? before,
    resume = {
      source,
      pts: position?.pts ?? null,
      epoch: position?.epoch ?? null,
      playing: state.playing || !!before?.playing,
      following: !!state.live?.following || !!before?.following,
      indexed: state.indexed,
    };
  state.live.displays.set(source.selectedTrackId, {
    units: state.contrastUnits,
    valid: state.validDisplay,
    mode: $('stretch').value,
    low: $('stretch-low').value,
    high: $('stretch-high').value,
    gamma: $('display-gamma').value,
  });
  if (state.pendingReviewSave) saveReview({ switching: true });
  source.selectTrack(want);
  return openVideo(state.file, state.sourceUrl, state.live, resume).catch(error);
}
async function openVideo(file, sourceUrl = null, live = null, resume = null) {
  if (!file) return;
  pause();
  projectionScheduler.reset();
  projectedFootprint = null;
  state.generation++;
  const own = state.generation;
  state.controller?.abort();
  state.decoder?.close();
  const held = handoverHolds.get(state.file);
  inset.setSource(null, null);
  if (resume) {
    // the same source, showing another of its tracks
  } else if (held?.live) {
    // WebSplat is still copying the ended recording: keep its storage until it has
    const old = state.source;
    held.closeLive = () => old.close();
  } else state.source?.close();
  state.decoder = null;
  // the review is kept for each track of a source that has two: fileKey() looks at it
  state.source = resume ? resume.source : null;
  state.file = file;
  state.sourceUrl = sourceUrl;
  state.live = live;
  state.resuming = resume;
  if (live && resume) live.following = resume.following;
  clearTimeout(liveTrack.timer);
  liveTrack.timer = null;
  liveTrack.wanted = false;
  poseTimeline.rebuild([]);
  state.origin = null;
  $('anchors-button').disabled = true;
  state.frames = [];
  state.frame = state.presentedFrame = state.pendingFrame = null;
  state.decoded = null;
  thermalWorkbench.setFrame(null, null, null, state.generation);
  state.number = 0;
  state.cursor = state.pinned = null;
  state.videoPointerInside = false;
  state.peaks = [];
  state.image = null;
  if (!resume) videoViewport.reset();
  $('frame-input').value = '';
  $('seek').value = 0;
  $('elapsed').textContent = $('duration').textContent = clock(0);
  syncFrameNavigation();
  const display = resume && live.displays.get(resume.source.selectedTrackId);
  state.contrastUnits = display?.units ?? null;
  state.contrastMode = display?.mode ?? 'auto';
  state.validDisplay = display?.valid ?? null;
  // an ended recording stays one while another of its tracks is opened
  state.indexed = !!resume?.indexed;
  state.indexPercent = 0;
  state.indexFailed = false;
  state.indexError = null;
  state.requestedNumber = null;
  state.requestedFrameId = null;
  state.initialFrameId = null;
  state.decoding = false;
  state.warnings = [];
  state.timeQuality = null;
  state.dirtyPose = !live;
  // the same recording keeps its thermal palette when the other track is shown
  if (!resume) {
    $('palette').value = 'Original';
    $('track-mode').value = 'pip';
    $('track-mode-label').hidden = true;
  }
  $('stretch').value = state.contrastMode;
  $('stretch-low').value = display?.low ?? '';
  $('stretch-high').value = display?.high ?? '';
  $('display-gamma').value = display?.gamma ?? '2';
  $('hover-reading').textContent = 'Hover over a frame to inspect a pixel.';
  $('peak-list').replaceChildren();
  $('thermal-marker-fields').replaceChildren();
  $('telemetry-fields').replaceChildren(...field('Recorded UTC', '—'), ...field('Position', '—'));
  state.seekGeneration++;
  splatPanel.reset();
  syncSplatButton();
  map?.clear();
  detectionsShown = null;
  $('legend-detection').hidden = true;
  updateVideoProjection();
  updateTrackLegend();
  $('video-canvas').hidden = true;
  $('empty-video').hidden = !!resume;
  $('source-name').textContent = file.name;
  $('video-info').disabled = false;
  queueVideoInformation();
  $('video-format').textContent = live
    ? 'LIVE · 0 frames'
    : `${(file.size / 1024 / 1024).toFixed(1)} MB · 0% · 0 frames`;
  clearErrors('log');
  for (const id of ['seek', 'previous', 'next', 'play', 'scan-peaks']) $(id).disabled = true;
  syncMarkFinding();
  const saved = (resume && live?.reviews.get(fileKey())) ?? storage.get(fileKey(), {});
  state.pendingReviewSave = saved.timelineOrigin === null;
  state.findings = Array.isArray(saved.findings)
    ? saved.findings
        .filter(
          (f) =>
            f &&
            typeof f.id === 'string' &&
            typeof f.label === 'string' &&
            finite(f.videoSeconds) &&
            (f.videoSeconds >= 0 || f.presentationUnavailable === true) &&
            finite(f.rawPixel?.x) &&
            finite(f.rawPixel?.y) &&
            Number.isInteger(f.rawPixel.x) &&
            f.rawPixel.x >= 0 &&
            Number.isInteger(f.rawPixel.y) &&
            f.rawPixel.y >= 0 &&
            (!f.ground || [f.ground.lat, f.ground.lon, f.ground.altMsl].every(finite)),
        )
        .map((f) => ({ ...f, temperatureC: finite(f.temperatureC) ? f.temperatureC : null }))
    : [];
  state.offset = finite(saved.offset) ? saved.offset : 0;
  try {
    state.anchors = validateTiePoints(saved.anchors || []);
  } catch {
    state.anchors = [];
  }
  state.fovOverride =
    finite(saved.fovOverride) && saved.fovOverride > 0 && saved.fovOverride < 179
      ? saved.fovOverride
      : null;
  setCalibration(savedCalibration(saved));
  state.rotationMode = savedRotationMode(saved);
  state.rotation = displayRotation(state.rotationMode, null);
  $('rotation').value = String(state.rotationMode);
  $('offset').value = state.offset;
  renderFindings();
  if (!resume) status(live ? `Connecting to ${live.url.host}…` : `Opening ${file.name} locally…`);
  let restoredOrigin = false;
  $('index-progress').hidden = !!live;
  $('index-progress').value = 0;
  syncLive();
  let retryFrom = 0;
  async function showInitialFrame() {
    while (state.decoder && state.initialFrameId === null && !state.frame && !state.decoding) {
      let decodable = retryFrom;
      while (decodable < state.frames.length && state.frames[decodable].decodable === false)
        decodable++;
      if (decodable >= state.frames.length) return;
      const first = resume
        ? frameAfterTrackSwitch(
            state.frames,
            decodable,
            resume,
            liveNow() && !live.finalised ? state.source.epochs - 1 : null,
            live?.following,
          )
        : decodable;
      if (first < 0) return;
      state.initialFrameId = state.frames[first].id;
      if (
        retryFrom === 0 &&
        decodable > 0 &&
        !state.warnings.includes(
          'Opening at the first decodable frame; earlier frames lack a keyframe',
        )
      )
        state.warnings.push('Opening at the first decodable frame; earlier frames lack a keyframe');
      const shown = await showFrame(first, { follow: true });
      if (own !== state.generation) return;
      if (shown === false && live && !state.frame) {
        // Include frames that arrived while this picture was decoding.
        retryFrom = first + 1;
        state.initialFrameId = null;
        continue;
      }
      if (shown && (live?.following || resume?.playing) && !state.playing) play();
      break;
    }
  }
  const handlers = {
    onLive: () => {
      if (own === state.generation) syncLive();
    },
    onStatus: (text) => {
      if (own === state.generation) status(text);
    },
    onBatch: (batch) => {
      if (own !== state.generation) return;
      // not push(...frames): a track switch hands over everything received so far
      for (const frame of batch.frames) state.frames.push(frame);
      if (batch.tracks) syncInset();
      if (live) {
        // live frames arrive in presentation order with id equal to index: nothing moves
        live.bytes = batch.progress.bytes;
        if (!(file instanceof File) && file.name !== state.source.name) {
          // the kind of stream, and so the recording's name, is known from its first bytes
          file.name = state.source.name;
          $('source-name').textContent = file.name;
        }
        if (!state.dirtyPose && !poseTimeline.extend(batch.frames)) state.dirtyPose = true;
      } else {
        state.frames.sort((a, b) => a.pts - b.pts || a.id - b.id);
        if (state.frame)
          state.number = Math.max(
            0,
            state.frames.findIndex((f) => f.id === state.frame.id),
          );
        if (state.requestedFrameId !== null)
          state.requestedNumber = state.frames.findIndex((f) => f.id === state.requestedFrameId);
        state.dirtyPose = true;
      }
      if (!state.decoder && state.frames.length) {
        const track = state.source.tracks.find((t) => t.id === state.frames[0].trackId);
        state.origin = finite(track?.presentationStart) ? 0 : state.frames[0].pts;
        if (!restoredOrigin && finite(track?.presentationStart)) {
          restoredOrigin = true;
          const oldOrigin =
            saved.timelineVersion === 2 && finite(saved.timelineOrigin)
              ? saved.timelineOrigin
              : state.source.frames.reduce((min, frame) => Math.min(min, frame.pts), Infinity);
          if (finite(oldOrigin) && (state.findings.length || state.anchors.length)) {
            const review = rebaseReviewTime(
              state.findings,
              state.anchors,
              oldOrigin,
              state.origin,
              track.presentationEnd,
              track.presentationStart,
            );
            state.findings = review.findings;
            state.anchors = review.anchors;
            if (Math.abs(oldOrigin - state.origin) > 1e-8)
              state.warnings.push('Saved review times updated to the MP4 presentation timeline');
            saveReview();
            renderFindings();
          }
        }
        $('anchors-button').disabled = false;
        if (state.pendingReviewSave) saveReview();
      }
      for (const warning of batch.warnings || [])
        if (!state.warnings.includes(warning)) state.warnings.push(warning);
      inspectClockLabels(batch.frames);
      if (!live) progress(batch);
      $('seek').max = extent();
      $('duration').textContent = clock(extent());
      syncFrameNavigation();
      videoIndexSummary();
      if (!state.decoder && state.frames.length) {
        state.decoder = new FrameDecoder(file, state.source, decoderStatus);
        syncFrameNavigation();
      }
      for (const id of ['seek', 'previous', 'next']) $(id).disabled = !state.frames.length;
      showInitialFrame().catch(error);
      if (live) {
        queueLiveTrack();
        syncLive();
        return;
      }
      if (performance.now() - state.lastTrack > 1200) {
        state.lastTrack = performance.now();
        updateVideoTrack();
      }
      status(
        `Indexing locally · ${state.indexPercent}% · ${state.frames.length.toLocaleString()} frames available${state.warnings.length ? ' · ' + state.warnings.at(-1) : ''}`,
      );
    },
    onDone: () => {
      if (own !== state.generation) return;
      state.indexed = true;
      state.indexPercent = 100;
      $('index-progress').value = 100;
      $('index-progress').hidden = true;
      videoIndexSummary();
      if (!state.frames.length)
        error(new Error('No video frames are visible in the recording’s presentation interval.'));
      else if (!state.frames.some((frame) => frame.decodable !== false))
        error(new Error('No decodable keyframe was found in this recording.'));
      updateVideoTrack();
      $('seek').max = extent();
      $('duration').textContent = clock(extent());
      syncFrameNavigation();
      syncSplatButton();
      status(
        `100% · ${state.frames.length.toLocaleString()} frames indexed · ${state.warnings.length ? state.warnings.join('; ') : 'ready for review'}`,
      );
    },
    onError: (e) => {
      if (own === state.generation && live) {
        // capture has stopped for good; what was received becomes an ordinary recording
        error(e);
        endLive();
      } else if (own === state.generation) {
        $('index-progress').hidden = true;
        state.indexed = true;
        state.indexFailed = true;
        state.indexError = e.message;
        videoIndexSummary();
        syncFrameNavigation();
        syncSplatButton();
        error(e);
        if (state.frames.length) status('Playable prefix retained; file indexing stopped.');
      }
    },
  };
  if (resume) {
    state.source = resume.source;
    state.indexed = resume.indexed;
    $('index-progress').hidden = true;
    resume.source.attach(handlers);
    return;
  }
  state.source = live
    ? new LiveSource(live.url, { ...handlers, password: live.password })
    : new LocalSource(file, handlers);
  if (live) {
    file.name = state.source.name;
    file.lastModified = live.started = state.source.started;
    $('source-name').textContent = file.name;
  }
}
async function showFrame(number, { follow = false } = {}) {
  if (!state.decoder || !state.frames.length) return;
  // any other frame request leaves the live edge
  if (state.live && !follow) {
    state.live.viewPosition = null;
    state.live.following = false;
  }
  number = Math.max(0, Math.min(state.frames.length - 1, number));
  if (state.frames[number].decodable === false) {
    const next = state.frames.findIndex((frame, i) => i >= number && frame.decodable !== false);
    if (next < 0) {
      status('Waiting for a keyframe; choose a later frame when indexing advances.');
      return;
    }
    number = next;
  }
  state.requestedNumber = number;
  state.requestedFrameId = state.frames[number].id;
  if (!thermalWorkbench.following)
    thermalWorkbench.invalidate('Seeking frame. Original pixels shown.');
  const own = state.generation,
    seek = ++state.seekGeneration,
    frame = state.frames[number];
  state.controller?.abort();
  const controller = new AbortController();
  state.controller = controller;
  state.decoding = true;
  thermalWorkbench.activity();
  const started = performance.now();
  let presenting = false;
  try {
    const decoded = await state.decoder.decode(frame, { signal: controller.signal });
    if (own !== state.generation || seek !== state.seekGeneration) return;
    // state.frame and state.decoded stay on the drawn frame until presentFrame,
    // so hover, projection and marking never see a frame that isn't on screen.
    state.pendingFrame = { frame, decoded };
    thermalWorkbench.setFrame(state.file, frame, decoded, state.generation);
    if (thermalWorkbench.following) {
      // Present the frame only with its own processed result, pacing playback to analysis.
      syncMarkFinding();
      await thermalWorkbench.ready;
      if (own !== state.generation || seek !== state.seekGeneration) return syncMarkFinding();
    }
    state.renderMs = performance.now() - started;
    state.decoding = false;
    decoderStatus(`${state.decoder.mode} · ${Math.round(state.renderMs)} ms/frame`);
    presenting = true;
    presentFrame();
    return true;
  } catch (e) {
    const failed =
      e.name !== 'AbortError' && own === state.generation && seek === state.seekGeneration;
    if (failed) {
      if (!(follow && state.live && !state.frame)) pause();
      state.requestedNumber = null;
      state.requestedFrameId = null;
      state.decoding = false;
      thermalWorkbench.activity();
      error(e);
    }
    // a failed presentation is reported once, not retried here
    if (!presenting) presentUndrawnFrame();
    syncMarkFinding();
    if (failed) return false;
  }
}
// Shows the pending frame with its controls; the only place state.frame and presentedFrame are set.
function presentFrame() {
  const { frame, decoded } = state.pendingFrame;
  state.pendingFrame = null;
  state.frame = frame;
  state.decoded = decoded;
  setRotation(displayRotation(state.rotationMode, frame.thermalMetadata));
  state.number =
    state.frames[frame.id] === frame
      ? frame.id
      : Math.max(
          0,
          state.frames.findIndex((f) => f.id === frame.id),
        );
  // the request stays outstanding until its frame is shown, so stepping counts from it
  if (state.requestedFrameId === frame.id) state.requestedNumber = state.requestedFrameId = null;
  state.peaks = [];
  if (decoded.kind === 'gray16' && $('palette').value === 'Original')
    $('palette').value = 'White hot';
  const seconds = frame.pts - state.origin;
  $('seek').value = seconds;
  $('elapsed').textContent = clock(seconds);
  syncFrameNavigation();
  $('empty-video').hidden = true;
  $('video-canvas').hidden = false;
  for (const id of ['seek', 'previous', 'next', 'play']) $(id).disabled = false;
  $('scan-peaks').disabled = decoded.kind !== 'gray16';
  syncContrastControls();
  for (const key of ['cursor', 'pinned'])
    if (state[key] && (state[key].x >= decoded.width || state[key].y >= decoded.height))
      state[key] = null;
  for (const [id, max] of [
    ['pixel-x', decoded.width - 1],
    ['pixel-y', decoded.height - 1],
  ]) {
    $(id).disabled = false;
    $(id).max = max;
  }
  $('pixel-x').value = state.cursor?.x ?? Math.floor(decoded.width / 2);
  $('pixel-y').value = state.cursor?.y ?? Math.floor(decoded.height / 2);
  thermalWorkbench.activity();
  renderImageSafely();
  state.presentedFrame = frame;
  state.resuming = null;
  syncMarkFinding();
  syncSplatButton();
  updateTelemetry();
  renderPeaks();
  updateInset();
  syncLive();
}
// A superseded follow seek can leave a frame pending once its analysis ends.
function presentUndrawnFrame() {
  if (!state.pendingFrame || state.decoding || thermalWorkbench.pending) return;
  try {
    presentFrame();
  } catch (e) {
    error(e);
  }
}
const canMark = () =>
  !!state.frame &&
  !!state.decoded &&
  state.presentedFrame === state.frame &&
  !state.pendingFrame &&
  state.markingGeneration !== state.generation &&
  !thermalWorkbench.pending;
// Marking needs the drawn frame, no pending analysis and no mark in progress.
function syncMarkFinding() {
  $('mark-finding').disabled = !canMark();
}
function syncContrastControls() {
  const enabled = !!state.decoded && !thermalWorkbench.plane;
  const units =
    state.decoded?.kind === 'gray16'
      ? calibration(state.frame?.thermalMetadata)
        ? 'celsius'
        : 'counts'
      : 'intensity';
  if (state.contrastUnits && state.contrastUnits !== units) {
    // Celsius limits must never become raw counts (or RGB intensities) when
    // calibration disappears or changes between frames.
    $('stretch').value = 'auto';
    state.validDisplay = null;
  }
  state.contrastUnits = units;
  $('stretch').disabled = $('stretch-low').disabled = $('stretch-high').disabled = !enabled;
  $('display-gamma').disabled = !enabled || $('stretch').value !== 'gamma';
  $('stretch-units').textContent =
    units === 'celsius' ? '°C' : units === 'counts' ? 'raw counts' : 'intensity (0–255)';
  $('stretch').querySelector('[value="auto"]').textContent =
    units === 'intensity' && videoPalette() === 'Original'
      ? 'Original levels'
      : units === 'celsius'
        ? 'Auto'
        : 'Auto 1–99%';
}
function displaySamples() {
  const d = state.decoded;
  if (d.kind === 'gray16') return d.data;
  const intensity = new Uint16Array(d.width * d.height);
  for (let i = 0; i < intensity.length; i++)
    intensity[i] = Math.round(
      0.2126 * d.data[i * 4] + 0.7152 * d.data[i * 4 + 1] + 0.0722 * d.data[i * 4 + 2],
    );
  return intensity;
}
function setDisplayLimits(limits) {
  const values =
    state.contrastUnits === 'celsius'
      ? limits.map((value) => celsius(value, state.frame.thermalMetadata))
      : limits;
  // Keep the round-trip precision of the numeric values. Rounding these
  // fields can move an exact threshold when Auto changes to a manual window.
  $('stretch-low').value = values[0];
  $('stretch-high').value = values[1];
  return values;
}
function displaySettings(samples) {
  const mode = $('stretch').value;
  state.contrastMode = mode;
  let window,
    tone = null,
    gamma = mode === 'gamma' ? $('display-gamma').valueAsNumber : 1;
  if (mode === 'auto') {
    const original = state.decoded.kind !== 'gray16' && videoPalette() === 'Original';
    // only temperatures have a scale of degrees for the curve
    if (state.contrastUnits === 'celsius' && !thermalWorkbench.plane)
      tone = toneTable(samples, state.frame.thermalMetadata);
    if (tone)
      window = setDisplayLimits([
        $('palette').value === 'GloryHot' ? tone.knee : tone.low,
        tone.top,
      ]);
    else window = setDisplayLimits(original ? [0, 255] : stretch(samples));
  } else window = [$('stretch-low').valueAsNumber, $('stretch-high').valueAsNumber];
  const badWindow = !window.every(finite) || window[1] <= window[0];
  const badGamma = !finite(gamma) || gamma < 0.1 || gamma > 5;
  for (const id of ['stretch-low', 'stretch-high']) {
    $(id).setCustomValidity(badWindow ? 'High must exceed Low.' : '');
    $(id).setAttribute('aria-invalid', String(badWindow));
  }
  $('display-gamma').setCustomValidity(badGamma ? 'Gamma must be between 0.1 and 5.' : '');
  $('display-gamma').setAttribute('aria-invalid', String(badGamma));
  $('display-note').textContent =
    badWindow || badGamma
      ? (badWindow ? 'High must exceed Low. ' : 'Gamma must be between 0.1 and 5. ') +
        'Showing the last valid display settings.'
      : tone
        ? toneNote(tone)
        : 'Editing Low/High locks the window. Gamma > 1 darkens the background; < 1 brightens it. GloryHot colours values above Low; cooler values stay grayscale.';
  if (thermalWorkbench.plane)
    $('display-note').textContent =
      'Processed results use an automatic window in score units. Switch Compare to Original to adjust these display controls.';
  if (badWindow || badGamma) {
    // Keep the current frame moving with valid display settings during edits;
    // do not freeze an old image underneath new telemetry or discard the edit.
    const previous = state.validDisplay;
    if (previous) {
      window = previous.window;
      gamma = previous.gamma;
      if (previous.tone) tone = toneForCalibration(previous.tone, state.frame.thermalMetadata);
    } else {
      const raw = sampleRange(samples);
      window =
        state.contrastUnits === 'celsius'
          ? raw.map((value) => celsius(value, state.frame.thermalMetadata))
          : raw;
      gamma = 1;
    }
  } else state.validDisplay = { window, gamma, tone };
  return {
    limits: stretch(samples, window, state.frame.thermalMetadata, {
      raw: state.contrastUnits !== 'celsius',
    }),
    gamma,
    tone,
  };
}
// what the automatic colours of this frame show
function toneNote(tone) {
  const glory = $('palette').value === 'GloryHot',
    start = `${glory ? 'Grey' : 'Lower part of the palette'}: the background`,
    end = `${glory ? 'Colours' : 'Upper part'}: hotter than that`;
  const [knee, top] = [tone.knee, tone.top].map((value) =>
    Number(celsius(value, state.frame.thermalMetadata).toFixed(1)),
  );
  return `Auto. ${start} up to about ${knee} °C. ${end}, the top colour at about ${top} °C and above.`;
}
function renderImageSafely() {
  // a pending frame is drawn by presentFrame with its own result
  if (state.pendingFrame) return;
  $('analysis-display-badge').hidden = !thermalWorkbench.plane;
  $('analysis-display-badge').textContent = thermalWorkbench.plane
    ? `Processed · ${thermalWorkbench.result.settings.method}`
    : '';
  try {
    makeImage();
  } catch (e) {
    $('stretch').value = 'auto';
    $('palette').value = state.decoded?.kind === 'gray16' ? 'White hot' : 'Original';
    syncContrastControls();
    try {
      makeImage();
    } catch (fatal) {
      state.image = null;
      state.presentedFrame = null;
      syncMarkFinding();
      updateVideoProjection();
      $('video-canvas').hidden = true;
      throw fatal;
    }
    error(new Error(`Display range reset to auto: ${e.message}`));
  }
}
function makeImage() {
  const d = state.decoded;
  if (!d) return;
  const samples = displaySamples();
  const settings = displaySettings(samples);
  let rgba;
  if (d.kind === 'gray16') {
    rgba = colorize(
      thermalWorkbench.plane || d.data,
      $('palette').value === 'Original' ? 'White hot' : $('palette').value,
      thermalWorkbench.plane ? thermalWorkbench.limits : settings.limits,
      thermalWorkbench.plane ? { gamma: 1 } : settings,
    );
  } else if (videoPalette() !== 'Original') {
    rgba = colorize(samples, videoPalette(), settings.limits, settings);
  } else
    rgba = $('stretch').value === 'auto' ? d.data : adjustRgba(d.data, settings.limits, settings);
  const image = new OffscreenCanvas(d.width, d.height);
  image
    .getContext('2d')
    .putImageData(new ImageData(new Uint8ClampedArray(rgba), d.width, d.height), 0, 0);
  state.image = image;
  paint();
  updateVideoProjection();
}
function updateVideoProjection() {
  const note = $('map-projection-note');
  note.hidden = !map?.videoProjection.enabled;
  if (note.hidden) {
    projectionScheduler.reset();
    projectedFootprint = null;
    return;
  }
  const { image, frame } = projected(),
    record = frame ? alignedRecord(frame) : null;
  // Never hold a formerly valid image across a pose/lens gap for rate limiting.
  const available =
    image &&
    validPose(record) &&
    finite(record.hfov_deg) &&
    record.hfov_deg > 0 &&
    record.hfov_deg < 179;
  projectionScheduler.request(state.playing && !!available);
}
function renderVideoProjection(playing, complete) {
  if (state.closed || !map?.videoProjection.enabled) {
    complete();
    return;
  }
  const note = $('map-projection-note');
  try {
    const { image, frame, decoded } = projected(),
      record = frame ? projectedRecord(frame) : null;
    note.textContent = map.videoProjection.update(image, record, elevation);
    if (!image && projectsThermal()) note.textContent = 'No thermal frame to project yet.';
    // thermal that has stopped coming is still projected, and said to be old
    const age = image && frame !== state.frame ? state.frame.pts - frame.pts : 0;
    if (age > STALE_SECONDS) note.textContent += ` Thermal frame is ${age.toFixed(0)} s old.`;
    if (record?.projection_yaw_smoothing)
      note.textContent += ` Yaw stabilisation: ${state.projectionYawSeconds} s (projection only).`;
    if (playing)
      note.textContent += ` Projection updates: up to ${(1000 / projectionScheduler.interval).toFixed(1)} fps.`;
    // the aircraft is where the frame on screen has it, whichever picture is projected
    const shown = frame === state.frame ? record : alignedRecord();
    if (decoded && frame) {
      const { width, height } = decoded;
      projectedFootprint = elevation.footprint(record, width, height);
      map.update(shown, projectedFootprint, state.frame.pts);
      map.videoProjection.frameId = frame.id;
      updateMapNote(projectedFootprint);
    } else {
      projectedFootprint = null;
      if (state.frame) map.update(shown, [], state.frame.pts);
    }
  } catch (e) {
    map.videoProjection.setEnabled(false);
    projectedFootprint = null;
    $('map-project-video').checked = false;
    note.textContent = `Video projection unavailable: ${e.message || String(e)}`;
    complete();
    return;
  }
  if (!playing) {
    complete();
    return;
  }
  // Include time through Cesium's next draw pass, not just CPU preparation.
  let finished = false;
  const finish = () => {
    if (finished) return;
    finished = true;
    remove();
    clearTimeout(timeout);
    complete();
  };
  const remove = map.viewer.scene.postRender.addEventListener(finish);
  const timeout = setTimeout(finish, 250);
  map.viewer.scene.requestRender();
  return () => {
    finished = true;
    remove();
    clearTimeout(timeout);
  };
}
function updateMapNote(footprint) {
  $('map-note').textContent =
    `${footprint?.reason ? footprint.reason + ' ' : ''}Ground picking: ${elevation.description}. Nominal FOV, pose and timing limit accuracy.`;
}
function paint(marker = state.thermalMarker ? hotSpot() : null) {
  if (!state.image) return;
  const canvas = $('video-canvas'),
    d = state.decoded;
  videoViewport.setFrame(d.width, d.height);
  if (canvas.width !== d.width || canvas.height !== d.height) {
    canvas.width = d.width;
    canvas.height = d.height;
  }
  const ctx = canvas.getContext('2d');
  ctx.save();
  if (state.rotation === 180) {
    ctx.translate(d.width, d.height);
    ctx.rotate(Math.PI);
  }
  ctx.drawImage(state.image, 0, 0);
  const roi = thermalWorkbench.roi;
  if (
    thermalWorkbench.root.open &&
    d.kind === 'gray16' &&
    roi &&
    (roi.x || roi.y || roi.width !== d.width || roi.height !== d.height)
  ) {
    ctx.strokeStyle = '#ffb85b';
    ctx.lineWidth = 1;
    ctx.setLineDash([5, 4]);
    ctx.strokeRect(roi.x + 0.5, roi.y + 0.5, roi.width - 1, roi.height - 1);
    ctx.setLineDash([]);
  }
  for (const [i, p] of state.peaks.entries()) {
    ctx.strokeStyle = '#ffe66d';
    ctx.lineWidth = 1;
    ctx.beginPath();
    ctx.arc(p.x, p.y, 7, 0, Math.PI * 2);
    ctx.stroke();
    ctx.fillStyle = '#ffe66d';
    ctx.font = '12px sans-serif';
    if (state.rotation === 180) {
      // keep the label upright, up and to the right of the peak as displayed
      ctx.save();
      ctx.translate(p.x - 9, p.y + 5);
      ctx.rotate(Math.PI);
      ctx.fillText(String(i + 1), 0, 0);
      ctx.restore();
    } else ctx.fillText(String(i + 1), p.x + 9, p.y - 5);
  }
  if (state.cursor) {
    const p = state.cursor;
    ctx.strokeStyle = '#67ffdf';
    ctx.lineWidth = 1;
    ctx.beginPath();
    ctx.moveTo(p.x - 7, p.y);
    ctx.lineTo(p.x + 7, p.y);
    ctx.moveTo(p.x, p.y - 7);
    ctx.lineTo(p.x, p.y + 7);
    ctx.stroke();
  }
  ctx.restore();
  paintThermalMarker(ctx, d, marker);
}
// A raw thermal frame's sample, measured once from its pixels.
const rawSamples = new WeakMap();
function rawSample(d, metadata) {
  if (!rawSamples.has(d))
    rawSamples.set(
      d,
      rawThermalSample(
        d.data,
        d.width,
        d.height,
        (count) => celsius(count, metadata),
        metadata?.temperature_calibration,
      ),
    );
  return rawSamples.get(d);
}
// The frame's own record for the hot spot, never the time-aligned pose of another frame.
function thermalRecord() {
  const d = state.decoded;
  if (!d) return null;
  if (d.kind === 'gray16')
    return { lens: 'thermal', thermal: rawSample(d, state.frame?.thermalMetadata) };
  const frame = state.frame,
    paired = inset.shown;
  if (!frame || !paired || !inset.decoded) return null;
  const record = currentRecord();
  return pairedRecord(
    record,
    frame,
    paired,
    rawSample(inset.decoded, paired.thermalMetadata),
    // Match Horizontal FOV. Only pairedRecord defaults a missing lens to wide for geometry.
    calibrated(record, frame)?.hfov_deg,
    // The thermal override wins, then its saved calibration, then the displayed track's file.
    inset.source.fovOverride ??
      applyCalibration(
        {
          optics: paired.thermalMetadata?.optics,
          hfov_deg: paired.thermalMetadata?.hfov_deg,
        },
        inset.source.calibration ?? state.calibration,
        true,
      ).hfov_deg,
    STALE_SECONDS,
    inset.drawnRotation,
  );
}
// After the thermal frame behind the marker changes without a new video frame.
function refreshHotSpot() {
  if (state.frame && state.decoded) paint();
  updateTelemetry();
}
function hotSpot(record = thermalRecord()) {
  return state.decoded ? thermalMarker(record, state.decoded.width, state.decoded.height) : null;
}
function paintThermalMarker(ctx, d, marker) {
  if (!marker || marker.reason) return;
  // The marker follows the displayed picture on every track while its text stays upright.
  const flip = state.rotation === 180,
    at = marker.inside ? marker : marker.edge,
    x = flip ? d.width - at.x : at.x,
    y = flip ? d.height - at.y : at.y,
    s = Math.max(1, d.width / 640),
    r = 9 * s;
  ctx.save();
  ctx.lineJoin = 'round';
  const stroke = (path) => {
    for (const [colour, width] of [
      ['#101418', 3.5 * s],
      ['#ff5a36', 1.5 * s],
    ]) {
      ctx.strokeStyle = colour;
      ctx.lineWidth = width;
      ctx.beginPath();
      path();
      ctx.stroke();
    }
  };
  const text =
      marker.temperatureC === null
        ? ''
        : `${marker.temperatureC.toFixed(1)} °C${marker.estimated ? ' (estimated)' : ''}`,
    size = Math.round(13 * s);
  ctx.font = `600 ${size}px sans-serif`;
  const textWidth = ctx.measureText(text).width;
  // Label up and to the right of the ring, or behind the arrow.
  let labelX = x + r * 1.3,
    labelY = y - r * 1.1;
  if (marker.inside) {
    // A held sample is older than this image: dashed ring, no centre ticks.
    if (marker.held) ctx.setLineDash([4 * s, 3 * s]);
    stroke(() => ctx.arc(x, y, r, 0, Math.PI * 2));
    ctx.setLineDash([]);
    if (!marker.held)
      stroke(() => {
        for (const [dx, dy] of [
          [1, 0],
          [-1, 0],
          [0, 1],
          [0, -1],
        ]) {
          ctx.moveTo(x + dx * r * 0.45, y + dy * r * 0.45);
          ctx.lineTo(x + dx * r * 1.6, y + dy * r * 1.6);
        }
      });
  } else {
    // Off this frame: an arrow on the nearest edge pointing towards it.
    const angle = at.angle + (flip ? Math.PI : 0),
      tipX = x - Math.cos(angle) * 3 * s,
      tipY = y - Math.sin(angle) * 3 * s,
      clear =
        r * 2.2 + (Math.abs(Math.cos(angle)) * textWidth + Math.abs(Math.sin(angle)) * size) / 2;
    labelX = tipX - Math.cos(angle) * clear - textWidth / 2;
    labelY = tipY - Math.sin(angle) * clear + size * 0.35;
    stroke(() => {
      for (const side of [-0.45, 0.45]) {
        ctx.moveTo(tipX, tipY);
        ctx.lineTo(
          tipX - Math.cos(angle + side) * r * 1.8,
          tipY - Math.sin(angle + side) * r * 1.8,
        );
      }
    });
  }
  if (text) {
    const tx = Math.max(2 * s, Math.min(d.width - textWidth - 2 * s, labelX)),
      ty = Math.max(size + s, Math.min(d.height - 4 * s, labelY));
    ctx.lineWidth = 2.5 * s;
    ctx.strokeStyle = '#101418';
    ctx.strokeText(text, tx, ty);
    ctx.fillStyle = '#ffffff';
    ctx.fillText(text, tx, ty);
  }
  ctx.restore();
}
function namedValue(record, name) {
  const item = record?.named_values?.[name];
  if (finite(item)) return item;
  if (finite(item?.value) && item.valid !== false) return item.value;
  return null;
}
function thermalRange(sample, marker) {
  return sample.minimum_c !== null
    ? `${sample.minimum_c.toFixed(2)} / ${sample.maximum_c.toFixed(2)} °C${marker?.estimated ? ' (estimated)' : ''}`
    : `${sample.minimum_count} / ${sample.maximum_count} raw`;
}
function updateHotSpotRows(record = thermalRecord(), marker = hotSpot(record)) {
  const rows = [];
  const add = (k, v) => rows.push(...field(k, v));
  if (marker) {
    const sample = record.thermal;
    // A raw thermal frame already has its own minimum and maximum row.
    if (state.decoded.kind !== 'gray16') {
      add('Thermal min / max', thermalRange(sample, marker));
      add(
        'Thermal sample',
        marker.held
          ? `Held ${marker.ageMs} ms`
          : marker.ageMs
            ? `${marker.ageMs} ms earlier`
            : 'This frame',
      );
    }
    add(
      'Hottest point',
      `${sample.maximum_px.join(', ')} of ${sample.size.join(' × ')}` +
        (marker.reason
          ? ` · not shown: ${marker.reason}`
          : marker.inside
            ? ''
            : ' · outside this view'),
    );
  }
  $('thermal-marker-fields').replaceChildren(...rows);
}
function updateTelemetry() {
  const record = currentRecord(),
    pose = alignedRecord(),
    p = pose?.position,
    g = pose?.gimbal_attitude,
    a = pose?.vehicle_attitude;
  const rows = [];
  const add = (k, v) => rows.push(...field(k, v));
  add('Recorded UTC', utcText(record?.utc_us));
  const selectedUtc =
    state.offset === 0 && !state.anchors.length
      ? (record?.pose_utc_us ?? record?.utc_us)
      : correctedUtc(state.frame?.pts - state.origin, record?.utc_us, state.offset, state.anchors);
  add('Pose UTC', utcText(selectedUtc));
  add(
    'Position',
    p ? `${(p.lat_e7 / 1e7).toFixed(7)}, ${(p.lon_e7 / 1e7).toFixed(7)}` : 'Unavailable',
  );
  add('Altitude AMSL', finite(p?.alt_amsl_m) ? `${p.alt_amsl_m.toFixed(1)} m` : '—');
  add(
    'Camera R / P / Y',
    g
      ? [g.roll_rad, g.pitch_rad, g.yaw_rad]
          .map((x) => (finite(x) ? ((x * 180) / Math.PI).toFixed(1) : '—'))
          .join(' / ') + '°'
      : 'Unavailable',
  );
  add(
    'Aircraft R / P / Y',
    a
      ? [a.roll_rad, a.pitch_rad, a.yaw_rad]
          .map((x) => (finite(x) ? ((x * 180) / Math.PI).toFixed(1) : '—'))
          .join(' / ') + '°'
      : 'Unavailable',
  );
  const hfov = (pose ?? calibrated(record, state.frame))?.hfov_deg;
  add('Horizontal FOV', finite(hfov) ? `${hfov.toFixed(2)}°` : 'Unavailable');
  const thermal = thermalRecord(),
    marker = hotSpot(thermal);
  updateHotSpotRows(thermal, marker);
  let low = namedValue(record, 'TMIN'),
    high = namedValue(record, 'TMAX');
  if (state.decoded?.kind === 'gray16') {
    const s = thermal.thermal;
    if (s) add('Frame min / max', thermalRange(s, marker));
  }
  if (low !== null || high !== null)
    add(
      'TMIN / TMAX (log)',
      `${low === null ? '—' : low.toFixed(1)} / ${high === null ? '—' : high.toFixed(1)} °C`,
    );
  const lidar = namedValue(record, 'SIYI_LIDR');
  if (lidar !== null) add('Lidar range', `${lidar.toFixed(1)} m`);
  $('telemetry-fields').replaceChildren(...rows);
  const basis =
    record?.time_alignment?.exposure_alignment ||
    record?.time_alignment?.basis ||
    record?.provenance?.format;
  $('timing-note').textContent = state.anchors.length
    ? `Time anchors active (${state.anchors.length}) plus telemetry offset ${state.offset.toFixed(1)}s; outside the anchor interval pose is unavailable.`
    : basis
      ? `Timing: ${basis}`
      : record
        ? 'Embedded telemetry; verify camera alignment before interpreting ground coordinates.'
        : 'No embedded telemetry in this frame.';
  let footprint = null;
  if (state.decoded) {
    const { width, height } = state.decoded;
    if (!map?.videoProjection.enabled) {
      footprint = elevation.footprint(pose, width, height);
      map?.update(pose, footprint, state.frame.pts);
    }
  }
  updateVideoProjection();
  updateDetections();
  updateMapNote(map?.videoProjection.enabled ? projectedFootprint : footprint);
  queueVideoInformation();
  if (state.cursor) inspectPixel(state.cursor);
  refreshLog();
}
// A hovered pixel stays under the still pointer when the display turns over; a pinned one is
// a detector pixel and stays where it is.
function setRotation(rotation) {
  if (rotation === state.rotation) return;
  state.rotation = rotation;
  const d = state.decoded,
    p = state.cursor;
  if (!d || !p || p === state.pinned || !state.videoPointerInside) return;
  if (p.x >= d.width || p.y >= d.height) return; // from a larger frame: cleared by the caller
  state.cursor = { x: d.width - 1 - p.x, y: d.height - 1 - p.y };
  $('pixel-x').value = state.cursor.x;
  $('pixel-y').value = state.cursor.y;
}
function displayPoint(event) {
  const d = state.decoded;
  if (!d) return null;
  const rect = $('video-canvas').getBoundingClientRect(),
    scale = Math.min(rect.width / d.width, rect.height / d.height),
    x = (event.clientX - rect.left - (rect.width - d.width * scale) / 2) / scale,
    y = (event.clientY - rect.top - (rect.height - d.height * scale) / 2) / scale;
  return rawPixel(x, y, d.width, d.height, state.rotation);
}
function inspectPixel(point) {
  if (!point || !state.decoded) return;
  const d = state.decoded,
    raw = d.kind === 'gray16' ? d.data[point.y * d.width + point.x] : null,
    temp = raw !== null ? celsius(raw, state.frame.thermalMetadata) : null;
  const projection = elevation.project(alignedRecord(), point.x, point.y, d.width, d.height);
  const ground = projection.point;
  map?.setHover(state.videoPointerInside ? ground : null);
  const level = ground?.terrain?.terrainLevel;
  const detail = Number.isInteger(level)
    ? ` · terrain L${level}${level < 12 ? ' (coarse)' : ''}`
    : '';
  $('hover-reading').textContent =
    `Raw pixel ${point.x}, ${point.y}${temp !== null ? ` · ${temp.toFixed(2)} °C` : raw !== null ? ` · ${raw} raw` : ' · display image (no calibrated temperature)'}${ground ? `\n${ground.lat.toFixed(7)}, ${ground.lon.toFixed(7)} (approx.)${detail}` : `\n${projection.status === 'loading' ? projection.reason : `Ground position unavailable: ${projection.reason}`}`}`;
}
function renderPeaks() {
  const nodes = state.peaks.map((p, i) => {
    const li = document.createElement('li'),
      button = document.createElement('button'),
      temp = celsius(p.value, state.frame?.thermalMetadata);
    button.textContent = `${i + 1}. ${p.x}, ${p.y} · ${temp === null ? p.value + ' raw' : temp.toFixed(2) + ' °C'} · ${p.scoreUnit ? `${p.contrast.toFixed(2)} ${p.scoreUnit}${p.singlePixel ? ' · pixel-scale excess' : ''}` : `contrast +${p.contrast.toFixed(1)} raw`}`;
    button.onclick = () => pinPixel({ x: p.x, y: p.y });
    li.append(button);
    return li;
  });
  $('peak-list').replaceChildren(...nodes);
}
async function markFinding() {
  if (!canMark()) return;
  const generation = state.generation,
    source = state.source,
    key = fileKey();
  const d = state.decoded,
    point = state.cursor || { x: Math.floor(d.width / 2), y: Math.floor(d.height / 2) },
    raw = d.kind === 'gray16' ? d.data[point.y * d.width + point.x] : null,
    record = currentRecord(),
    pose = alignedRecord();
  const finding = {
    id: crypto.randomUUID(),
    source: { name: state.file.name, size: state.file.size, lastModified: state.file.lastModified },
    frameId: state.frame.id,
    // frames are numbered within their track
    trackId: state.frame.trackId,
    frameNumber: state.number,
    originalPts: state.frame.pts,
    ...(state.live
      ? { liveEpoch: state.frame.epoch, sourceTimestampTicks: state.frame.sourceTimestampTicks }
      : {}),
    videoSeconds: state.frame.pts - state.origin,
    recordedUtcUs: record?.utc_us ?? null,
    poseUtcUs:
      state.offset === 0 && !state.anchors.length
        ? (record?.pose_utc_us ?? record?.utc_us)
        : correctedUtc(state.frame.pts - state.origin, record?.utc_us, state.offset, state.anchors),
    rawPixel: { ...point },
    rawValue: raw,
    analysis: thermalWorkbench.provenance(point),
    temperatureC: raw === null ? null : celsius(raw, state.frame.thermalMetadata),
    displayRotationDegrees: state.rotation,
    projectionRawRotationDegrees: 0,
    clockQualityWarnings: [...state.warnings],
    metadataRotationDegrees:
      state.frame.thermalMetadata?.rotation_deg ?? record?.rotation_deg ?? null,
    alignment: { offsetSeconds: state.offset, tiePoints: state.anchors.map((p) => ({ ...p })) },
    ground: null,
    groundUnavailableReason: null,
    calibration: state.frame.thermalMetadata
      ? {
          scaleK: state.frame.thermalMetadata.temperature_scale_k,
          offsetK: state.frame.thermalMetadata.temperature_offset_k,
          sourceSha256: state.frame.thermalMetadata.source_sha256,
        }
      : null,
    cameraPose: pose
      ? {
          position: pose.position,
          vehicle_attitude: pose.vehicle_attitude,
          gimbal_attitude: pose.gimbal_attitude,
          hfov_deg: pose.hfov_deg,
        }
      : null,
    fovSource: pose?.hfov_source ?? record?.hfov_source ?? 'unavailable',
    elevation: elevation.terrain?.provenance?.() ?? { source: 'Terrain not configured' },
    quality: 'Unconfirmed observation; nominal geometry and clock/elevation uncertainty apply',
    createdAt: new Date().toISOString(),
  };
  state.markingGeneration = generation;
  syncMarkFinding();
  try {
    let projection = elevation.project(pose, point.x, point.y, d.width, d.height);
    if (projection.status === 'loading') {
      // A View change can leave this track's review off screen before terrain resolves.
      if (state.live) saveReview();
      status('Resolving terrain for the marked pixel…');
      projection = await elevation.resolve(pose, point.x, point.y, d.width, d.height);
    }
    if (state.source !== source || state.closed) return;
    const other = key !== fileKey();
    const review = other && state.live.reviews.get(key);
    const findings = other ? review.findings : state.findings;
    finding.ground = projection.point;
    finding.groundUnavailableReason = projection.reason;
    finding.label = `F${String(1 + Math.max(0, ...findings.map((f) => Number(/^F(\d+)$/.exec(f.label)?.[1]) || 0))).padStart(3, '0')}`;
    findings.push(finding);
    if (other) {
      storage.set(key, review);
      return;
    }
  } finally {
    if (state.generation === generation) {
      state.markingGeneration = null;
      syncMarkFinding();
    }
  }
  saveReview();
  renderFindings();
  status(`Marked ${finding.label} at raw pixel ${point.x}, ${point.y}`);
}
function renderFindings() {
  $('finding-count').textContent = state.findings.length;
  $('export-findings').disabled = !state.findings.length;
  const nodes = state.findings.map((f) => {
    const li = document.createElement('li'),
      button = document.createElement('button'),
      remove = document.createElement('button');
    button.textContent = `${f.label} · ${f.presentationUnavailable ? 'outside clip' : clock(f.videoSeconds)} · ${f.temperatureC === null ? 'no pixel temperature' : f.temperatureC.toFixed(2) + ' °C'}`;
    button.disabled = f.presentationUnavailable === true;
    button.title = f.note || 'Review this observation';
    button.onclick = () => {
      pause();
      const generation = state.generation,
        choice = ++state.pins;
      showFrame(frameAt(state.frames, f.videoSeconds, state.origin))
        .then(() => {
          // a pixel chosen while the frame was being fetched stands
          if (generation !== state.generation || choice !== state.pins || !state.decoded) return;
          if (f.rawPixel.x >= state.decoded.width || f.rawPixel.y >= state.decoded.height) return;
          pinPixel({ ...f.rawPixel });
        })
        .catch(error);
    };
    remove.textContent = '×';
    remove.className = 'delete';
    remove.setAttribute('aria-label', `Delete ${f.label}`);
    remove.onclick = () => {
      state.findings = state.findings.filter((x) => x.id !== f.id);
      saveReview();
      renderFindings();
    };
    const note = document.createElement('input');
    note.className = 'finding-note';
    note.type = 'text';
    note.maxLength = 2000;
    note.placeholder = 'Add a note';
    note.value = f.note || '';
    note.setAttribute('aria-label', `Note for ${f.label}`);
    note.onchange = () => {
      f.note = note.value;
      saveReview();
      button.title = f.note || 'Review this observation';
    };
    li.append(button, remove, note);
    return li;
  });
  if (!nodes.length) {
    const li = document.createElement('li');
    li.className = 'muted';
    li.textContent = 'Marked observations will appear here.';
    nodes.push(li);
  }
  $('finding-list').replaceChildren(...nodes);
  map?.setFindings(state.findings);
}
function download(name, data) {
  const blob = new Blob([JSON.stringify(data, null, 2) + '\n'], { type: 'application/json' }),
    url = URL.createObjectURL(blob),
    a = document.createElement('a');
  a.href = url;
  a.download = name;
  a.click();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
}
function exportFindings(geojson) {
  const common = {
    schema: 'fire.review.findings.v1',
    source: state.file
      ? { name: state.file.name, size: state.file.size, lastModified: state.file.lastModified }
      : null,
    exportedAt: new Date().toISOString(),
    quality: 'Review observations; not confirmed ignition detections',
  };
  const data = geojson
    ? {
        type: 'FeatureCollection',
        ...common,
        features: state.findings
          .filter((f) => f.ground)
          .map((f) => ({
            type: 'Feature',
            id: f.id,
            geometry: { type: 'Point', coordinates: [f.ground.lon, f.ground.lat] },
            properties: f,
          })),
        unmappedFindings: state.findings.filter((f) => !f.ground),
      }
    : { ...common, findings: state.findings };
  download(`fire-findings.${geojson ? 'geojson' : 'json'}`, data);
  $('export-dialog').close();
}
async function play() {
  if (!state.frames.length) return;
  if (state.playing) {
    pause();
    return;
  }
  if (state.live) state.live.viewPosition = null;
  state.playing = true;
  if (!thermalWorkbench.following)
    thermalWorkbench.invalidate('Playback started. Original pixels shown.');
  thermalWorkbench.activity();
  const playEpoch = ++state.playEpoch;
  $('play').textContent = 'Pause';
  $('play').setAttribute('aria-label', 'Pause video');
  const own = state.generation;
  // the frame on screen when Play is pressed is held too, from now.
  // played is how much media time the frame has been shown for: each
  // poll adds the wall time since the last at the speed then in force,
  // so a Speed change applies from when it is made
  let last = performance.now(),
    played = 0,
    speed = Number($('speed').value);
  while (state.playing && own === state.generation && playEpoch === state.playEpoch) {
    // show the frame until the next one is due, rather than for its
    // own duration: frames a recorder skipped (empty MP4 samples)
    // leave gaps in the timestamps that no frame's duration covers.
    // Wait in short steps, looking again each time: a Speed change
    // applies straight away, even in a long gap, and while indexing is
    // still going the next frame may not be indexed yet (a gap at the
    // end of an index batch), or a later batch may sort an earlier B
    // frame in ahead of it.
    let frame = state.frame;
    for (;;) {
      const now = performance.now();
      played += ((now - last) / 1000) * speed;
      last = now;
      speed = Number($('speed').value);
      if (state.frame !== frame) {
        // a seek's frame has arrived (Play pressed while it was still
        // decoding, when next was already from the new position): hold
        // that one, from now
        frame = state.frame;
        played = 0;
      }
      if (liveNow() && state.live.following) {
        // at the live edge: show the newest frame as soon as there is one
        if (state.frames.length - 1 > (state.requestedNumber ?? state.number)) break;
        await new Promise((r) => setTimeout(r, 20));
        if (!state.playing || playEpoch !== state.playEpoch) break;
        continue;
      }
      const next = state.frames[state.number + 1],
        known = next && frame && next.pts > frame.pts,
        hold = known ? next.pts - frame.pts : frameDuration(frame),
        wait = ((hold - played) / speed) * 1000;
      if ((state.indexed || !frame || next) && wait <= 0) break;
      if (liveNow() && !next && wait <= 0) {
        // playback from an earlier point has caught up with the stream
        state.live.following = true;
        syncLive();
        continue;
      }
      await new Promise((r) => setTimeout(r, wait > 0 ? Math.min(wait, 50) : 50));
      if (!state.playing || playEpoch !== state.playEpoch) break;
    }
    if (!state.playing || own !== state.generation || playEpoch !== state.playEpoch) break;
    const current = state.requestedNumber ?? state.number;
    if (liveNow() && state.live.following) {
      last = performance.now();
      played = 0;
      if (current < state.frames.length - 1)
        await showFrame(state.frames.length - 1, { follow: true });
      continue;
    }
    if (current >= state.frames.length - 1) {
      if (state.indexed) {
        pause();
        break;
      }
      await new Promise((r) => setTimeout(r, 100));
      continue;
    }
    last = performance.now();
    played = 0;
    await showFrame(current + 1);
  }
}
function refreshLog(force = false) {
  if (!state.log) return;
  const record = currentRecord(),
    utc = state.frame
      ? correctedUtc(state.frame.pts - state.origin, record?.utc_us, state.offset, state.anchors)
      : null;
  const visible =
    $('log-time-mode').value === 'latest'
      ? state.log
      : !finite(utc)
        ? {
            ...state.log,
            mission: { id: null, items: [], segments: [], complete: false, confirmed: false },
            fences: [],
            selectedFenceVersion: null,
            home: null,
            selection: {
              mode: 'at-time',
              utcUs: null,
              uncertain: ['Video time unavailable; choose Latest in log for an overview'],
            },
          }
        : selectLogAt(state.log, utc);
  state.visibleLog = visible;
  const key = [
    visible.mission?.id,
    visible.mission?.items?.length,
    visible.mission?.confirmed,
    visible.selectedFenceVersion?.id,
    visible.home?.sourceRef?.byteOffset,
  ].join('|');
  if (force || key !== state.logRenderKey) {
    map?.setLog(visible, elevation);
    state.logRenderKey = key;
  }
  const confidence = visible.mission?.items?.length
    ? visible.mission.complete
      ? visible.mission.confirmed
        ? 'confirmed'
        : 'unconfirmed'
      : 'partial'
    : 'no applicable plan';
  const uncertain =
    visible.selection?.utcUs === null
      ? ' · time unavailable'
      : visible.selection?.uncertain?.length
        ? ' · uncertain time'
        : '';
  $('log-summary').textContent =
    `${state.log.source?.name || 'Flight log'} · ${visible.mission?.items?.length || 0} mission items · ${visible.fences?.length || 0} fences · ${confidence}${uncertain}`;
  $('log-summary').title = $('log-summary').textContent;
}
function loadLog(file) {
  if (!file) return;
  state.logWorker?.terminate();
  const worker = new Worker(new URL('./domain/log.worker.js', import.meta.url), { type: 'module' });
  state.logWorker = worker;
  errors.delete('log');
  showErrors();
  status(`Reading ${file.name} locally…`);
  worker.onmessage = ({ data }) => {
    if (worker !== state.logWorker) return;
    if (data.type === 'progress') {
      const p = data.progress;
      status(`Reading log · ${Math.round((100 * p.bytesRead) / p.totalBytes)}%`);
    }
    if (data.type === 'log') {
      state.log = data.log;
      state.logRenderKey = null;
      $('log-time-mode').disabled = false;
      refreshLog(true);
      status(
        `Flight log loaded${state.log.diagnostics?.length ? ' · ' + state.log.diagnostics.length + ' diagnostic types (available in Settings)' : ''}`,
      );
      worker.terminate();
      state.logWorker = null;
    }
    if (data.type === 'error') {
      error(data.message, 'log');
      worker.terminate();
      state.logWorker = null;
    }
  };
  worker.onerror = (e) => {
    if (worker === state.logWorker) error(new Error(e.message), 'log');
  };
  worker.postMessage({ file });
}
// ?url= video and ?log= flight log downloads; a newer open of the same kind replaces them.
// pending: the in-flight download; owned: the release of the open downloaded copy.
const pending = { video: null, log: null },
  owned = { video: {}, log: {} };
function cancelDownload(kind) {
  pending[kind]?.abort();
  pending[kind] = null;
}
function releaseOwned(kind) {
  owned[kind].release?.();
  owned[kind].release = null;
}
// Pending handovers keep the ?url= download's lock until WebSplat has its own copy;
// one hold per file, counted over all its pending handovers.
const handoverHolds = new Map();
function holdDownload(file) {
  let hold = handoverHolds.get(file);
  if (hold) {
    hold.count++;
    return hold;
  }
  if (file === state.file && state.live) {
    // an ended live recording's storage lives as long as its source
    hold = { live: true, count: 1 };
    handoverHolds.set(file, hold);
    return hold;
  }
  if (file !== state.file || !state.sourceUrl || !owned.video.release) return null;
  hold = { release: owned.video.release, count: 1 };
  owned.video.release = null;
  handoverHolds.set(file, hold);
  return hold;
}
function releaseDownload(file, hold) {
  if (!hold || --hold.count > 0) return;
  handoverHolds.delete(file);
  if (hold.live) return hold.closeLive?.();
  if (file === state.file && !owned.video.release) owned.video.release = hold.release;
  else hold.release();
}
function splatSource() {
  const track = state.source?.tracks?.find((t) => t.id === state.frames[0]?.trackId);
  return {
    kind: sourceKind(state.source?.format, track?.codec),
    width: track?.width ?? state.decoded?.width,
    height: track?.height ?? state.decoded?.height,
  };
}
const splatPanel = new SplatPanel({
  map: () => map,
  elevation,
  frames: () => state.frames,
  current: () => state.frame,
  origin: () => state.origin ?? 0,
  extent: () => extent(),
  record: (frame) => alignedRecord(frame),
  file: () => state.file,
  source: splatSource,
  hfov: () => state.fovOverride,
  timingCorrected: () => timingCorrected(state.offset, state.anchors),
  websplatUrl: () => window.VIEWER_CONFIG?.websplatUrl,
  clock,
  setMapMode,
  restoreTrack: () => updateVideoTrack(),
  trackHint: (text) => ($('map-track-hint').textContent = text),
  trackChanged: () => updateTrackLegend(),
  holdDownload,
  releaseDownload,
  onStatus: status,
  onError: error,
});
let splatKey = null;
function syncSplatButton() {
  const key = `${state.generation}:${state.indexed}:${state.indexFailed}:${state.decoded?.kind}:${state.fovOverride}`;
  if (key === splatKey) return;
  splatKey = key;
  const track = state.source?.tracks?.find((t) => t.id === state.frames[0]?.trackId),
    { thermal, video } = trackKinds();
  if (thermal && video) {
    // WebSplat is given the whole file, and reads one video track from it
    splatPanel.setAvailability(
      'A recording with both video and thermal cannot be sent to WebSplat.',
    );
    return;
  }
  splatPanel.setAvailability(
    splatUnavailable({
      frames: state.frames,
      indexed: state.indexed,
      indexFailed: state.indexFailed,
      format: state.source?.format,
      codec: track?.codec,
      decodedKind: state.decoded?.kind,
      fovOverride: state.fovOverride,
    }),
  );
}
function downloadRow(name, url, cancel) {
  const row = document.createElement('div'),
    title = document.createElement('strong'),
    bar = document.createElement('progress'),
    text = document.createElement('span'),
    button = document.createElement('button');
  row.className = 'download';
  row.setAttribute('role', 'group');
  row.setAttribute('aria-label', `Download ${name}`);
  title.textContent = `Downloading ${name}`;
  title.title = url.href;
  bar.max = 1;
  text.className = 'muted';
  text.textContent = `Connecting to ${url.host}…`;
  button.textContent = 'Cancel';
  button.onclick = cancel;
  row.append(title, button, bar, text);
  $('downloads').append(row);
  return { row, bar, text };
}
async function openUrl(kind, href) {
  const video = kind === 'video';
  let url;
  try {
    url = parseRemoteUrl(href, location.href);
  } catch (e) {
    error(e, kind);
    return;
  }
  cancelDownload(kind);
  const controller = new AbortController();
  pending[kind] = controller;
  // a superseded download must not touch the status, errors or the open file
  const current = () => pending[kind] === controller && !controller.signal.aborted;
  const name = remoteName(url),
    ui = downloadRow(name, url, () => controller.abort());
  status(`Downloading ${name}…`);
  try {
    const { file, release } = await downloadFile(url, {
      extensions: video ? VIDEO_EXTENSIONS : LOG_EXTENSIONS,
      kind: video ? 'video' : 'flight log',
      signal: controller.signal,
      onProgress: (text, fraction) => {
        if (!current()) return;
        if (fraction === null) ui.bar.removeAttribute('value');
        else ui.bar.value = fraction;
        ui.text.textContent = text;
        status(`Downloading ${name} · ${text}`);
      },
    });
    if (!current()) return release();
    pending[kind] = null;
    await handOver(
      owned[kind],
      { file, release },
      video ? (f) => openVideo(f, url.href) : loadLog,
    ).catch((e) => error(e, kind));
  } catch (e) {
    if (pending[kind] !== controller) return; // superseded
    pending[kind] = null;
    if (e?.name === 'AbortError') status(`Download of ${name} cancelled`);
    else error(e, kind);
  } finally {
    ui.row.remove();
  }
}
$('open-video').onclick = $('empty-open').onclick = () => $('video-file').click();
$('video-file').onchange = (e) => {
  const file = e.target.files[0];
  e.target.value = '';
  if (file) cancelDownload('video');
  openVideo(file).catch(error);
  if (file) releaseOwned('video');
};
$('open-log').onclick = () => $('log-file').click();
$('log-file').onchange = (e) => {
  const file = e.target.files[0];
  e.target.value = '';
  if (file) cancelDownload('log');
  loadLog(file);
  if (file) releaseOwned('log');
};
$('play').onclick = play;
$('go-live').onclick = goLive;
$('track-mode').onchange = applyTrackMode;
// the stage scrolls when the picture is zoomed in: keep the inset where it is in view
$('video-stage').addEventListener('scroll', () => {
  const stage = $('video-stage');
  $('thermal-inset').style.transform = `translate(${stage.scrollLeft}px, ${stage.scrollTop}px)`;
});
// the inset can be dragged anywhere on the stage, and stays there for later visits
const insetPlace = draggableInset($('thermal-inset'), $('video-stage'), {
  load: () => storage.get('apcg.thermalInset.place', null),
  save: (place) => storage.set('apcg.thermalInset.place', place),
});
const insetObserver = new ResizeObserver(insetPlace.layout);
insetObserver.observe($('video-stage'));
insetObserver.observe($('thermal-inset'));
const thermalOnly = () => {
  $('track-mode').value = 'thermal';
  applyTrackMode();
};
$('thermal-inset').onclick = (event) => {
  // the click that ends a drag is not a request for the thermal view
  if (!insetPlace.dragged(event)) thermalOnly();
};
const INSET_ARROWS = {
  ArrowLeft: [-1, 0],
  ArrowRight: [1, 0],
  ArrowUp: [0, -1],
  ArrowDown: [0, 1],
};
$('thermal-inset').onkeydown = (event) => {
  const arrow = INSET_ARROWS[event.key];
  if (event.key !== 'Enter' && event.key !== ' ' && !arrow) return;
  // an arrow with a modifier is the browser's or the page's own
  if (arrow && (event.altKey || event.ctrlKey || event.metaKey || event.shiftKey)) return;
  event.preventDefault();
  // not also the page's keys: Space plays and pauses, the arrows step frames
  event.stopPropagation();
  if (arrow) insetPlace.nudge(...arrow);
  // a key is never the end of a drag
  else thermalOnly();
};
$('live-end').onclick = () => {
  pause();
  endLive();
};
$('live-save').onclick = saveLive;
$('live-close').onclick = () => $('live-dialog').close();
$('open-live').onclick = () => {
  if (state.live) $('live-url').value = state.live.url.href;
  $('live-dialog').showModal();
};
$('live-form').onsubmit = (event) => {
  event.preventDefault();
  const text = $('live-url').value,
    password = $('live-password').value;
  $('live-password').value = '';
  $('live-dialog').close();
  let same = false;
  try {
    same = liveNow() && parseLiveUrl(text).url.href === state.live.url.href;
  } catch {
    /* reported by openLive */
  }
  // the same stream: keep what has been received and reconnect with this password
  if (same) {
    state.live.password = password || null;
    state.source.setPassword(password);
  } else openLive(text, password);
};
$('previous').onclick = () => {
  pause();
  showFrame((state.requestedNumber ?? state.number) - 1);
};
$('next').onclick = () => {
  pause();
  showFrame((state.requestedNumber ?? state.number) + 1);
};
$('frame-jump').onsubmit = (event) => {
  event.preventDefault();
  const input = $('frame-input'),
    number = Number(input.value);
  if (
    !input.reportValidity() ||
    !Number.isInteger(number) ||
    number < 1 ||
    number > state.frames.length
  )
    return;
  pause();
  showFrame(number - 1).catch(error);
};
$('video-zoom').onchange = (event) => videoViewport.setZoom(event.target.value);
$('seek').oninput = (e) => {
  pause();
  showFrame(frameAt(state.frames, Number(e.target.value), state.origin));
};
for (const id of ['palette', 'stretch', 'stretch-low', 'stretch-high', 'display-gamma']) {
  const update = () => {
    try {
      syncContrastControls();
      if (id === 'palette') updateInset();
      if (!state.decoded) return;
      if (id === 'stretch' && $('stretch').value === 'gamma' && state.contrastMode === 'auto')
        setDisplayLimits(
          state.decoded.kind === 'gray16' ? sampleRange(state.decoded.data) : [0, 255],
        );
      if ((id === 'stretch-low' || id === 'stretch-high') && $('stretch').value === 'auto')
        $('stretch').value = 'fixed';
      syncContrastControls();
      renderImageSafely();
    } catch (e) {
      error(e);
    }
  };
  if (['stretch-low', 'stretch-high', 'display-gamma'].includes(id)) $(id).oninput = update;
  else $(id).onchange = update;
}
state.thermalMarker = storage.get('apcg.thermalMarker.enabled', true) !== false;
$('thermal-marker').checked = state.thermalMarker;
$('thermal-marker').onchange = (e) => {
  state.thermalMarker = e.target.checked;
  storage.set('apcg.thermalMarker.enabled', state.thermalMarker);
  paint();
};
$('rotation').onchange = (e) => {
  state.rotationMode = e.target.value === 'auto' ? 'auto' : Number(e.target.value);
  setRotation(displayRotation(state.rotationMode, state.frame?.thermalMetadata));
  updateInset();
  saveReview();
  if (state.cursor) inspectPixel(state.cursor);
  paint();
};
// Selects a pixel until another is chosen; the pointer passing over the video does not change it.
function pinPixel(point, fields = true) {
  state.pins++;
  state.cursor = state.pinned = point;
  if (fields) {
    $('pixel-x').value = point.x;
    $('pixel-y').value = point.y;
  }
  paint();
  inspectPixel(point);
}
// The pointer's cross goes with the pointer; a pinned pixel comes back.
function pointerLeftImage() {
  state.videoPointerInside = false;
  map?.setHover(null);
  if (state.cursor === state.pinned) return;
  state.cursor = state.pinned;
  if (!state.decoded) return;
  if (state.cursor) {
    $('pixel-x').value = state.cursor.x;
    $('pixel-y').value = state.cursor.y;
    inspectPixel(state.cursor);
  } else {
    $('pixel-x').value = Math.floor(state.decoded.width / 2);
    $('pixel-y').value = Math.floor(state.decoded.height / 2);
    $('hover-reading').textContent = 'Hover over a frame to inspect a pixel.';
  }
  paint();
}
$('video-canvas').onpointermove = (e) => {
  const point = displayPoint(e);
  if (!point) return pointerLeftImage();
  state.videoPointerInside = true;
  $('pixel-x').value = point.x;
  $('pixel-y').value = point.y;
  state.cursor = point;
  inspectPixel(point);
  paint();
};
$('video-canvas').onpointerleave = pointerLeftImage;
// A press and release in one place keeps that pixel when the pointer moves away. Taken from
// the release itself: a touch has left by the time of its click, and the video may have been
// scrolled under a still pointer. A drag is not a choice.
let pressed = null;
$('video-canvas').onpointercancel = () => {
  pressed = null;
  pointerLeftImage();
};
$('video-canvas').onpointerdown = (e) => {
  pressed = e.isPrimary && e.button === 0 ? { id: e.pointerId, x: e.clientX, y: e.clientY } : null;
};
$('video-canvas').onpointerup = (e) => {
  const from = pressed;
  pressed = null;
  if (!from || from.id !== e.pointerId || !state.decoded) return;
  if (Math.hypot(e.clientX - from.x, e.clientY - from.y) > 4) return;
  const point = displayPoint(e);
  if (point) pinPixel(point);
};
for (const id of ['pixel-x', 'pixel-y'])
  $(id).oninput = () => {
    if (!state.decoded) return;
    const x = Number($('pixel-x').value),
      y = Number($('pixel-y').value);
    if (
      !Number.isInteger(x) ||
      !Number.isInteger(y) ||
      x < 0 ||
      y < 0 ||
      x >= state.decoded.width ||
      y >= state.decoded.height
    )
      return;
    // not written back: the field is being typed in
    pinPixel({ x, y }, false);
  };
$('mark-finding').onclick = markFinding;
$('scan-peaks').onclick = () => {
  if (state.decoded?.kind !== 'gray16') return;
  state.peaks = thermalPeaks(state.decoded.data, state.decoded.width, state.decoded.height);
  paint();
  renderPeaks();
};
$('offset').oninput = (e) => {
  const value = Number(e.target.value);
  if (!finite(value)) return;
  state.offset = value;
  updateVideoTrack();
  saveReview();
  updateTelemetry();
};
$('offset-reset').onclick = () => {
  state.offset = 0;
  $('offset').value = 0;
  updateVideoTrack();
  saveReview();
  updateTelemetry();
};
// Decimal latitude, longitude of the last map click, for pasting into other tools.
function mapClicked(point) {
  $('map-click-position').textContent = `${point.lat.toFixed(6)}, ${point.lon.toFixed(6)}`;
  $('map-click-copy').disabled = false;
}
$('map-click-copy').onclick = async () => {
  try {
    await navigator.clipboard.writeText($('map-click-position').textContent);
    status('Click position copied.');
  } catch {
    error(new Error('The browser refused the copy; select the position text instead.'));
  }
};
// The Google layers cannot be chosen, or stepped onto with the arrow keys, without their key.
function syncMapTiles() {
  for (const option of $('map-tiles').options)
    if (imageryNeedsKey(option.value)) option.disabled = !state.config.googleMapsApiKey?.trim();
  $('map-tiles').value = state.config.imagery ?? 'none';
}
syncMapTiles();
let tilesArrowed = false,
  tileChoices = 0;
$('map-tiles').onchange = async (e) => {
  // a touch picker reports its choice here; arrow keys keep the list open
  if (!tilesArrowed) showMapTiles(false);
  tilesArrowed = false;
  const choice = ++tileChoices;
  try {
    if (await map?.setImagery(e.target.value))
      state.config = {
        ...state.config,
        imagery: map.configuration.imagery,
        ...(imageryNeedsKey(map.configuration.imagery)
          ? { googleMapsApiKey: map.configuration.googleMapsApiKey }
          : {}),
      };
  } catch (failure) {
    error(failure);
  }
  // once the latest choice settles, the list shows what the map has
  if (map && choice === tileChoices) $('map-tiles').value = map.configuration.imagery;
};
// Contour lines come from the terrain heights, so they need terrain configured.
function syncContours() {
  map?.setContours($('map-contours').checked ? Number($('map-contour-metres').value) : 0);
}
$('map-contours').onchange = $('map-contour-metres').onchange = syncContours;
// Measuring: map clicks add points to a path until Measure is released; Clear starts again.
if (map)
  map.onMeasure = (measure) => ($('map-measure-distance').textContent = measureText(measure));
function setMeasuring(on) {
  $('map-measure').setAttribute('aria-pressed', String(on));
  $('map-measure').classList.toggle('selected', on);
  $('map-measure-readout').hidden = !on && !map?.measurePoints.length;
  map?.setMeasuring(on);
}
$('map-measure').onclick = () =>
  setMeasuring($('map-measure').getAttribute('aria-pressed') !== 'true');
$('map-measure-clear').onclick = () => {
  map?.clearMeasure();
  $('map-measure-readout').hidden = $('map-measure').getAttribute('aria-pressed') !== 'true';
};
// The layers button below the zoom buttons opens the tile list.
function showMapTiles(show) {
  const focused = document.activeElement === $('map-tiles');
  tilesArrowed = false;
  $('map-tiles').hidden = !show;
  $('map-layers').setAttribute('aria-expanded', String(show));
  if (show) $('map-tiles').focus();
  else if (focused) $('map-layers').focus();
}
$('map-layers').onclick = () => showMapTiles($('map-tiles').hidden);
// Arrow keys change the tiles with the list open; Enter or a click on an entry closes it.
// A click on the select itself is a touch browser opening its own picker.
$('map-tiles').onclick = (e) => {
  if (e.target !== e.currentTarget) showMapTiles(false);
};
$('map-tiles').onkeydown = (e) => {
  if (e.key === 'Enter') {
    // focus moves to the layers button: keep this Enter from pressing it
    e.preventDefault();
    showMapTiles(false);
  } else if (/^(Arrow|Home|End|Page)/.test(e.key) || (e.key.length === 1 && e.key !== ' '))
    tilesArrowed = true; // the keys that move through the list, type-ahead included
};
document.addEventListener('pointerdown', (e) => {
  if (!e.target.closest?.('.map-layers')) showMapTiles(false);
});
document.addEventListener('keydown', (e) => {
  if (e.key !== 'Escape') return;
  if (document.querySelector('dialog[open]')) return;
  // one Escape closes the tile list, the next leaves measuring
  if (!$('map-tiles').hidden) showMapTiles(false);
  else {
    // a text field, a dropdown or fullscreen has its own use for Escape; a checkbox does not
    const field = e.target.closest?.('input, textarea, select, [contenteditable="true"]');
    const plain = ['range', 'checkbox', 'radio', 'button', 'submit'].includes(field?.type);
    if (document.fullscreenElement || (field && !plain)) return;
    if ($('map-measure').getAttribute('aria-pressed') === 'true') setMeasuring(false);
  }
});
function setMapMode(mode) {
  map?.setMode(mode);
  for (const m of ['2d', '3d']) {
    $(`map-${m}`).classList.toggle('selected', m === mode);
    $(`map-${m}`).setAttribute('aria-pressed', String(m === mode));
  }
}
for (const mode of ['2d', '3d']) $(`map-${mode}`).onclick = () => setMapMode(mode);
$('log-time-mode').onchange = () => refreshLog(true);
$('map-follow').onchange = (e) => map?.setFollow(e.target.checked);
$('map-project-video').onchange = (e) => {
  map?.videoProjection.setEnabled(e.target.checked);
  updateTelemetry();
};
$('map-project-track').onchange = () => updateTelemetry();
$('map-center').onclick = () => map?.centerCurrent();
$('map-zoom-in').onclick = () => map?.zoom(true);
$('map-zoom-out').onclick = () => map?.zoom(false);
$('dismiss-error').onclick = () => clearErrors();
$('video-info').onclick = () => {
  pause();
  refreshVideoInformation();
  $('video-info-dialog').showModal();
};
$('download-video-info').onclick = () => {
  const report = videoInformation(state, alignedRecord()),
    name = (state.file?.name || 'video').replace(/\.[^.]+$/, '') + '-video-info.json';
  download(name, JSON.parse(metadataJSON(report.raw)));
};
$('settings-button').onclick = () => {
  for (const [id, key] of [
    ['google-key', 'googleMapsApiKey'],
    ['terrain-url', 'terrainUrl'],
    ['terrain-datum', 'terrainDatum'],
    ['geoid-offset', 'amslToEllipsoidMetres'],
  ])
    $(id).value = state.config[key] ?? '';
  $('fov-override').value = state.fovOverride ?? '';
  $('projection-yaw-seconds').value = String(state.projectionYawSeconds);
  $('log-diagnostics').textContent = state.visibleLog
    ? JSON.stringify(
        {
          source: state.log.source,
          selection: state.visibleLog.selection,
          mission: {
            id: state.visibleLog.mission?.id,
            complete: state.visibleLog.mission?.complete,
            confirmed: state.visibleLog.mission?.confirmed,
          },
          home: state.visibleLog.home,
          diagnostics: state.visibleLog.diagnostics,
        },
        null,
        2,
      )
    : 'No flight log loaded.';
  $('settings-dialog').showModal();
};
let calibrationSelection = 0;
function calibrationChanged() {
  saveReview();
  updateVideoTrack();
  renderFindings();
  // a calibration changes the field of view the hot spot is placed through
  refreshHotSpot();
}
$('calibration-file').onchange = async (event) => {
  const file = event.target.files?.[0];
  event.target.value = '';
  if (!file) return;
  const selection = ++calibrationSelection;
  const generation = state.generation;
  const current = () => selection === calibrationSelection && generation === state.generation;
  $('calibration-clear').hidden = false;
  try {
    if (file.size > 4 * 1024 * 1024) throw new Error('The calibration file is too large.');
    const value = JSON.parse(await file.text());
    if (!current()) return;
    setCalibration(parseCalibration(value));
    calibrationChanged();
  } catch (error) {
    if (!current()) return;
    $('calibration-clear').hidden = !state.calibration;
    $('calibration-status').textContent = `Not loaded: ${error.message}`;
  }
};
$('calibration-clear').onclick = () => {
  ++calibrationSelection;
  setCalibration(null);
  calibrationChanged();
};
$('apply-settings').onclick = async () => {
  const generation = state.generation;
  try {
    // a Google layer cannot outlive its key
    const keyless = imageryNeedsKey($('map-tiles').value) && !$('google-key').value.trim();
    const config = {
      imagery: keyless ? 'satellite' : $('map-tiles').value,
      googleMapsApiKey: $('google-key').value,
      terrainUrl: $('terrain-url').value,
      terrainDatum: $('terrain-datum').value,
      amslToEllipsoidMetres: Number($('geoid-offset').value),
    };
    if (!finite(config.amslToEllipsoidMetres)) throw new Error('Geoid offset must be finite.');
    const fov = $('fov-override').value === '' ? null : Number($('fov-override').value);
    if (fov !== null && (!finite(fov) || fov <= 0 || fov >= 179))
      throw new Error('FOV must be between 0 and179 degrees.');
    const projectionYawSeconds = Number($('projection-yaw-seconds').value);
    if (![0, 1, 2].includes(projectionYawSeconds))
      throw new Error('Invalid projection yaw smoothing.');
    $('apply-settings').disabled = true;
    const applied = await map?.configure(config);
    if (map && applied === false) return;
    // markers are placed with the height reference in use
    detectionsShown = null;
    state.config = map ? { ...map.configuration } : config;
    syncMapTiles();
    state.projectionYawSeconds = projectionYawSeconds;
    if (generation === state.generation) state.fovOverride = fov;
    saveReview();
    syncSplatButton();
    $('settings-dialog').close();
    updateVideoTrack();
    renderFindings();
    if (state.log) refreshLog(true);
    // the hot spot is placed through the field of view
    refreshHotSpot();
    if (generation !== state.generation)
      status('Map settings applied; the FOV override was not copied to the replacement video.');
  } catch (e) {
    error(e);
  } finally {
    $('apply-settings').disabled = false;
  }
};
$('anchors-button').onclick = () => {
  $('anchors-json').value = JSON.stringify(
    state.anchors.map((p) => ({
      videoSeconds: p.videoSeconds,
      utc: new Date(p.utcUs / 1000).toISOString(),
    })),
    null,
    2,
  );
  $('anchors-dialog').showModal();
};
$('apply-anchors').onclick = () => {
  try {
    state.anchors = validateTiePoints(JSON.parse($('anchors-json').value));
    saveReview();
    $('anchors-dialog').close();
    updateVideoTrack();
    updateTelemetry();
  } catch (e) {
    error(e);
  }
};
$('import-anchors').onclick = () => $('anchors-file').click();
$('anchors-file').onchange = async (e) => {
  const file = e.target.files[0];
  e.target.value = '';
  if (!file) return;
  try {
    if (file.size > 1024 * 1024) throw new Error('Anchor file exceeds 1 MiB.');
    const data = JSON.parse(await file.text());
    validateTiePoints(data);
    $('anchors-json').value = JSON.stringify(data, null, 2);
  } catch (e) {
    error(e);
  }
};
$('export-anchors').onclick = () => {
  try {
    const points = validateTiePoints(JSON.parse($('anchors-json').value));
    download(
      'fire-time-anchors.json',
      points.map((p) => ({
        videoSeconds: p.videoSeconds,
        utc: new Date(p.utcUs / 1000).toISOString(),
      })),
    );
  } catch (e) {
    error(e);
  }
};
$('export-findings').onclick = () => $('export-dialog').showModal();
$('export-json').onclick = () => exportFindings(false);
$('export-geojson').onclick = () => exportFindings(true);
$('video-stage').ondragover = (e) => e.preventDefault();
$('video-stage').ondrop = (e) => {
  e.preventDefault();
  const file = e.dataTransfer.files[0];
  if (file) cancelDownload('video');
  openVideo(file).catch(error);
  if (file) releaseOwned('video');
};
document.addEventListener('keydown', (e) => {
  if (
    e.target.closest('textarea,select,[contenteditable="true"]') ||
    document.querySelector('dialog[open]')
  )
    return;
  const input = e.target.closest('input');
  if (input && !['range', 'checkbox', 'radio', 'button', 'submit'].includes(input.type)) return;
  if (!e.ctrlKey && !e.metaKey && !e.altKey && !e.defaultPrevented) {
    const inward = ['+', '='].includes(e.key) || e.code === 'NumpadAdd';
    const outward = ['-', '−'].includes(e.key) || e.code === 'NumpadSubtract';
    if (inward || outward) {
      e.preventDefault();
      map?.zoom(inward);
      return;
    }
  }
  if (e.target.matches('input,button')) return;
  if (e.code === 'Space') {
    e.preventDefault();
    play();
  }
  if (e.code === 'ArrowRight') {
    e.preventDefault();
    pause();
    showFrame((state.requestedNumber ?? state.number) + 1);
  }
  if (e.code === 'ArrowLeft') {
    e.preventDefault();
    pause();
    showFrame((state.requestedNumber ?? state.number) - 1);
  }
  if (e.code === 'KeyM') markFinding();
});
window.addEventListener('beforeunload', () => {
  state.closed = true;
  projectionScheduler.destroy();
  clearTimeout(terrainRefresh);
  clearTimeout(videoInfoRefresh);
  state.generation++;
  state.controller?.abort();
  state.decoder?.close();
  state.source?.close();
  state.logWorker?.terminate();
  thermalWorkbench.close();
  videoViewport.close();
  map?.destroy();
});
// A small diagnostics surface for qualification and future source adapters.
window.fireViewer = {
  state,
  thermalAnalysis: thermalWorkbench,
  splatPanel,
  videoViewport,
  openVideo,
  openLive,
  endLive,
  openUrl,
  showFrame,
  loadLog,
  markFinding,
  elevation,
  get map() {
    return map;
  },
  get pose() {
    return alignedRecord();
  },
  get thermalMarker() {
    return hotSpot();
  },
};
const params = new URLSearchParams(location.search);
if (params.get('live')) {
  // #pw= is never sent to this site; drop it from the address bar once read
  const password = new URLSearchParams(location.hash.slice(1)).get('pw');
  if (password) history.replaceState(null, '', location.pathname + location.search);
  openLive(params.get('live'), password);
} else if (params.get('url')) openUrl('video', params.get('url'));
if (params.get('log')) openUrl('log', params.get('log'));
