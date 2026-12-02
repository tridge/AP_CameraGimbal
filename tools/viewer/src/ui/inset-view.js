/** Picture-in-picture: the raw thermal frame that goes with the video frame on screen. */
import { FrameDecoder } from '../media/native-decoder.js';
import { calibration, colorize, stretch, toneTable } from '../domain/thermal.js';

export const STALE_SECONDS = 1;

/** Index of the newest frame at or before pts, or -1; frames are in presentation order. */
export function frameBefore(frames, pts) {
  let lo = 0,
    hi = frames.length;
  while (lo < hi) {
    const mid = (lo + hi) >>> 1;
    if (frames[mid].pts <= pts) lo = mid + 1;
    else hi = mid;
  }
  return lo - 1;
}

export class InsetView {
  constructor(
    canvas,
    {
      onError = () => {},
      onDraw = () => {},
      onFrameChange = () => {},
      decoderFor = (file, source) => new FrameDecoder(file, source),
    } = {},
  ) {
    this.canvas = canvas;
    this.onError = onError;
    this.onDraw = onDraw;
    this.onFrameChange = onFrameChange;
    this.decoderFor = decoderFor;
    this.source = null;
    this.decoder = null;
    this.shown = this.target = null;
    this.busy = false;
    this.generation = 0;
  }
  /** source: {tracks, frames, readPacket} of the thermal track, or null to switch off. */
  setSource(file, source) {
    // a decode still running belongs to the old source: its result is dropped
    this.generation++;
    this.busy = false;
    this.decoder?.close();
    this.decoder = null;
    this.source = source;
    this.shown = this.target = this.failed = this.decoded = this.image = null;
    this.canvas.hidden = true;
    if (source) this.decoder = this.decoderFor(file, source);
  }
  /**
   * Show the thermal frame that goes with the video frame on screen: the newest at or
   * before its pts, of the same epoch. palette is a thermal palette name; rotation gives
   * the display rotation in degrees for a thermal frame's metadata.
   */
  update(video, palette, rotation = (metadata) => metadata?.rotation_deg || 0) {
    if (!this.source) return;
    this.palette = palette;
    this.rotation = rotation;
    this.video = video;
    const frames = this.source.frames,
      found = frames[frameBefore(frames, video.pts)],
      // a frame of an earlier run of the stream does not go with this one
      frame = found && (found.epoch ?? 0) === (video.epoch ?? 0) ? found : null;
    this.target = frame;
    this.mark();
    if (!frame) return;
    if (frame === this.shown) {
      try {
        if (palette !== this.drawnPalette || rotation(frame.thermalMetadata) !== this.drawnRotation)
          this.draw(frame, this.decoded);
      } catch (e) {
        this.onError(e);
      }
      return;
    }
    // a frame that would not decode is not tried again for every video frame
    if (!this.busy && frame !== this.failed) this.run().catch((e) => this.onError(e));
  }
  // Whether the picture drawn still goes with the video frame, and how old it is.
  mark() {
    const shown = this.shown,
      video = this.video;
    if (shown && ((shown.epoch ?? 0) !== (video.epoch ?? 0) || shown.pts > video.pts)) {
      // from after a seek back, or from another run of the stream
      this.shown = this.image = this.decoded = null;
      this.onDraw();
    }
    if (!this.shown) this.canvas.hidden = true;
    this.canvas.classList.toggle(
      'stale',
      !!this.shown && video.pts - this.shown.pts > STALE_SECONDS,
    );
  }
  // one decode at a time, always of the frame wanted when it starts
  async run() {
    const generation = this.generation;
    this.busy = true;
    try {
      while (
        generation === this.generation &&
        this.target &&
        this.target !== this.shown &&
        this.target !== this.failed
      ) {
        const frame = this.target;
        this.failed = frame; // until it has decoded
        let decoded;
        try {
          decoded = await this.decoder.decode(frame);
          if (generation !== this.generation) return;
          if (decoded.kind !== 'gray16') throw new Error('The thermal track did not decode to raw');
        } catch (e) {
          if (generation !== this.generation) return;
          if (e.name !== 'AbortError') this.onError(e);
          // a frame asked for meanwhile is still tried
          continue;
        }
        this.failed = null;
        // Playback may have moved on to a later frame: this one is still the newest
        // there is to show. After a seek back, or to another run, it is not wanted.
        const target = this.target;
        if (target && (target.epoch ?? 0) === (frame.epoch ?? 0) && frame.pts <= target.pts) {
          this.draw(frame, decoded);
          this.mark();
        }
      }
    } finally {
      if (generation === this.generation) this.busy = false;
    }
  }
  draw(frame, decoded) {
    const metadata = frame.thermalMetadata,
      tone = calibration(metadata) ? toneTable(decoded.data, metadata) : null,
      rgba = colorize(decoded.data, this.palette, tone ? null : stretch(decoded.data), { tone }),
      image = new OffscreenCanvas(decoded.width, decoded.height);
    image.getContext('2d').putImageData(new ImageData(rgba, decoded.width, decoded.height), 0, 0);
    const canvas = this.canvas,
      context = canvas.getContext('2d');
    canvas.width = decoded.width;
    canvas.height = decoded.height;
    context.save();
    const turned = this.rotation(frame.thermalMetadata);
    if (turned === 180) {
      context.translate(decoded.width, decoded.height);
      context.rotate(Math.PI);
    }
    context.drawImage(image, 0, 0);
    context.restore();
    canvas.hidden = false;
    const markerChanged = frame !== this.shown || turned !== this.drawnRotation;
    this.shown = frame;
    this.decoded = decoded;
    // as the sensor gave it, for projecting onto the map
    this.image = image;
    this.drawnPalette = this.palette;
    this.drawnRotation = turned;
    this.onDraw();
    if (markerChanged) this.onFrameChange();
  }
  close() {
    this.setSource(null, null);
  }
}
