// The camera muxer emits one video track and one length-prefixed access unit
// per moof/mdat. No recording index or full GOP needs to be held in memory.
'use strict';

function box(bytes, name, offset = 0) {
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  while (offset + 8 <= bytes.length) {
    const size = view.getUint32(offset);
    if (size < 8 || size > bytes.length - offset) break;
    if (String.fromCharCode(...bytes.subarray(offset + 4, offset + 8)) === name)
      return bytes.subarray(offset + 8, offset + size);
    offset += size;
  }
  throw new Error('Missing MP4 box ' + name);
}

function decoderConfig(moov) {
  let data = moov;
  for (const type of ['trak', 'mdia', 'minf', 'stbl', 'stsd']) data = box(data, type);
  return box(box(data, 'hvc1', 8), 'hvcC', 78);
}

async function play(path, wasmBinary) {
  let core;
  const response = await fetch(path, {cache: 'no-store'});
  // native: the stream is not one this decoder handles, so the page shows its own error
  if (!response.ok) throw Object.assign(new Error('HTTP ' + response.status), {native: true});
  const reader = response.body.getReader();
  let chunk = new Uint8Array(0);
  // set when the stream had to be waited for, i.e. the decoder was at the live edge
  let caughtUp = false;
  async function read(size) {
    const bytes = new Uint8Array(size);
    let used = 0;
    while (used < size) {
      if (!chunk.length) {
        const waited = performance.now();
        const next = await reader.read();
        if (performance.now() - waited > 5) caughtUp = true;
        if (next.done) throw new Error('Stream ended');
        chunk = next.value;
      }
      const count = Math.min(size - used, chunk.length);
      bytes.set(chunk.subarray(0, count), used);
      chunk = chunk.subarray(count);
      used += count;
    }
    return bytes;
  }

  let initialized = false, canvas, context, startTime, mediaTime;
  for (;;) {
    const header = await read(8);
    const size = new DataView(header.buffer).getUint32(0);
    if (size < 8 || size > 16 * 1024 * 1024) throw new Error('Invalid MP4 box size');
    const data = await read(size - 8);
    const type = String.fromCharCode(...header.subarray(4));
    if (type === 'moov') {
      let config;
      try { config = decoderConfig(data); } catch (error) { throw Object.assign(error, {native: true}); }
      if (initialized) throw new Error('Unexpected MP4 initialization');
      importScripts('/hevc-codec.js');
      core = await HevcDecoder({wasmBinary});
      const address = core._malloc(config.length);
      if (!address) throw new Error('Decoder memory exhausted');
      core.HEAPU8.set(config, address);
      const result = core._configure(address, config.length);
      core._free(address);
      if (result < 0) throw new Error('Unsupported HEVC configuration');
      initialized = true;
    } else if (type === 'moof') {
      const tfdt = box(box(data, 'traf'), 'tfdt');
      const view = new DataView(tfdt.buffer, tfdt.byteOffset, tfdt.byteLength);
      mediaTime = (tfdt[0] ? Number(view.getBigUint64(4)) : view.getUint32(4)) / 90;
      // tfdt advances a nominal frame per frame sent, so frames the server skips
      // look like lag: measure only the backlog built up since the last wait
      if (startTime === undefined || caughtUp) startTime = performance.now() - mediaTime;
      caughtUp = false;
    } else if (type === 'mdat') {
      if (!initialized || mediaTime === undefined) throw new Error('Missing HEVC initialization');
      const address = core._sample_buffer(data.length);
      if (!address) throw new Error('HEVC packet too large');
      core.HEAPU8.set(data, address);
      const result = core._decode();
      if (result < 0) throw new Error('HEVC decode failed');
      if (result && !pendingFrame) {
        const width = core._width(), height = core._height();
        const ptr = core._pixels();
        if (!ptr) throw new Error('HEVC frame conversion failed');
        if (!canvas || canvas.width !== width || canvas.height !== height) {
          canvas = new OffscreenCanvas(width, height);
          context = canvas.getContext('2d', {alpha: false});
        }
        const pixels = new Uint8ClampedArray(core.HEAPU8.buffer, ptr, width * height * 4);
        context.putImageData(new ImageData(pixels, width, height), 0, 0);
        const frame = canvas.transferToImageBitmap();
        pendingFrame = true;
        postMessage({frame}, [frame]);
      }
      // Restart at the live edge if decoding persistently falls behind.
      if (performance.now() - startTime - mediaTime > 1800) throw new Error('Live stream lag');
    }
  }
}

let pendingFrame = false;
onmessage = ({data}) => {
  if (data === 'displayed') { pendingFrame = false; return; }
  if (data.path === '/live/video1.mp4' || data.path === '/live/video2.mp4')
    play(data.path, data.wasm).catch(error => postMessage({error: error.message, native: !!error.native}));
};
