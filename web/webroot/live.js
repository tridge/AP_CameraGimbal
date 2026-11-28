(() => {
  const script = document.currentScript;
  const video = document.getElementById('live-video');
  const stream = document.getElementById('live-stream');
  const status = document.getElementById('live-status');
  const enable = document.getElementById('manual-enable');
  const controlStatus = document.getElementById('control-status');
  const rate = document.getElementById('live-rate');
  const rateValue = document.getElementById('live-rate-value');
  const zoom = document.getElementById('live-zoom');
  const zoomValue = document.getElementById('live-zoom-value');
  const attitudeDial = document.getElementById('attitude-dial');
  const attitudeWorld = document.getElementById('attitude-world');
  const attitudeHeading = document.getElementById('attitude-heading');
  const attitudeRoll = document.getElementById('attitude-roll');
  const attitudePitch = document.getElementById('attitude-pitch');
  const attitudeYaw = document.getElementById('attitude-yaw');
  const attitudeRollRate = document.getElementById('attitude-roll-rate');
  const attitudePitchRate = document.getElementById('attitude-pitch-rate');
  const attitudeYawRate = document.getElementById('attitude-yaw-rate');
  const attitudeStatus = document.getElementById('attitude-status');
  if (!script || !video || !stream || !status) return;
  let retry = null;
  let paused = false;
  // Source replacements must preserve a pause made with the native controls.
  video.autoplay = false;
  video.addEventListener('pause', () => {
    if (video.paused && !video.ended && !video.error) paused = true;
  });
  video.addEventListener('play', () => { if (!video.paused) paused = false; });
  let startedAt = 0;
  let worker, capture;
  // fetched once per page: the server sends every asset with no-store
  let wasm = null;
  const stopSoftware = () => {
    if (worker) worker.terminate();
    worker = null;
    if (capture) capture.getTracks().forEach(track => track.stop());
    capture = null;
    if (video.srcObject) video.srcObject = null;
  };
  const software = nativeDetail => {
    const canvas = document.createElement('canvas');
    const context = canvas.getContext('bitmaprenderer');
    if (!context || !canvas.captureStream || !window.Worker) return false;
    const current = new Worker('/hevc-worker.js');
    worker = current;
    video.removeAttribute('src');
    video.load();
    const failed = (detail, native) => {
      if (worker !== current) return;
      const shown = native ? nativeDetail : detail;
      if (capture && video.paused) paused = true;
      stopSoftware();
      reconnect(L.liveUnavailable + shown);
    };
    current.onerror = event => failed(event.message || L.errorDecode);
    current.onmessage = ({data}) => {
      if (worker !== current) { data.frame?.close(); return; }
      if (data.error) { failed(data.error, data.native); return; }
      const frame = data.frame;
      if (canvas.width !== frame.width || canvas.height !== frame.height) {
        canvas.width = frame.width;
        canvas.height = frame.height;
      }
      context.transferFromImageBitmap(frame);
      if (!capture) {
        capture = canvas.captureStream();
        video.srcObject = capture;
        if (!paused) video.play().catch(() => {});
      }
      current.postMessage('displayed');
    };
    status.textContent = L.connecting + ' (HEVC WASM)';
    const path = '/live/video' + (Number(stream.value) + 1) + '.mp4';
    wasm ??= fetch('/hevc-codec.wasm', {credentials: 'same-origin'}).then(response => {
      if (!response.ok) throw new Error('HTTP ' + response.status);
      return response.arrayBuffer();
    });
    wasm.then(binary => { if (worker === current) current.postMessage({path, wasm: binary}); },
              error => { wasm = null; failed(error.message); });
    return true;
  };
  const start = () => {
    stopSoftware();
    if (retry !== null) { window.clearTimeout(retry); retry = null; }
    startedAt = performance.now();
    video.playbackRate = 1;
    status.textContent = L.connecting;
    const path = '/video' + (Number(stream.value) + 1);
    const rtsp = document.getElementById('live-rtsp');
    rtsp.textContent = 'rtsp://' + location.hostname + ':' + rtsp.dataset.port + path;
    video.src = '/live' + path + '.mp4?start=' + Date.now();
    video.load();
    if (!paused) video.play().catch(() => {});
  };
  const reconnect = message => {
    status.textContent = message + L.retrying;
    if (retry === null) retry = window.setTimeout(start, 1500);
  };
  const describeVideo = () => {
    status.textContent = L.livePrefix + video.videoWidth + '×' + video.videoHeight + (capture ? ' (HEVC WASM)' : '');
  };
  video.addEventListener('loadedmetadata', describeVideo);
  video.addEventListener('playing', describeVideo);
  video.addEventListener('ended', () => { if (!worker && video.ended) reconnect(L.streamEnded); });
  video.addEventListener('error', () => {
    if (worker) return;
    const names = ['', L.errorAborted, L.errorNetwork, L.errorDecode, L.errorUnsupported];
    const detail = video.error ? (names[video.error.code] || (L.errorCode + video.error.code)) + (video.error.message ? ': ' + video.error.message : '') : L.unknownError;
    if (script.dataset.hevc === '1' && (video.error?.code === 3 || video.error?.code === 4) && software(detail)) return;
    reconnect(L.liveUnavailable + detail);
  });
  // Native players can keep playing an old buffer after an underrun.
  // Reopen at a fresh IDR: seeking a growing HTTP MP4 can fail or decode
  // the old backlog again. Leave an intentional pause alone.
  const catchUp = () => {
    if (worker || video.paused || video.seeking || video.readyState < 2 || !video.buffered.length) return;
    if (performance.now() - startedAt < 5000) return; // let a new decoder settle
    const last = video.buffered.length - 1;
    const end = video.buffered.end(last);
    const lead = end - video.currentTime;
    // Drain short bursts in place. Reconnecting over a VPN costs a handshake
    // and a fresh keyframe, which can take longer than the burst itself.
    if (lead > 3) start();
    else video.playbackRate = lead > 0.8 ? 1.25 : 1;
  };
  window.setInterval(catchUp, 250);
  try {
    const selected = sessionStorage.getItem('camera.live.stream');
    if ([...stream.options].some(option => option.value === selected)) stream.value = selected;
    const selectedRate = Number(sessionStorage.getItem('camera.live.rate'));
    if (rate && selectedRate >= Number(rate.min) && selectedRate <= Number(rate.max)) {
      rate.value = selectedRate;
      rateValue.textContent = Number(rate.value).toFixed(0) + '°/s';
    }
  } catch (_) {}
  stream.addEventListener('change', () => {
    try { sessionStorage.setItem('camera.live.stream', stream.value); } catch (_) {}
    start();
  }); start();
  if (!enable || !controlStatus || !zoom || !zoomValue) return;
  let lease = '', held = null, renewing = false, leaving = false;
  let zoomEditing = false, zoomPending = false, zoomWanted = null, zoomGeneration = 0;
  const asyncZoom = script.dataset.zoomAsync === '1';
  zoomValue.textContent = '—';
  const controls = [...document.querySelectorAll('[data-direction]'), document.getElementById('live-center'), rate, zoom].filter(Boolean);
  const refreshControls = () => { controls.forEach(control => { control.disabled = !lease; }); };
  enable.checked = false; refreshControls();
  let sequence = 0, outstanding = 0;
  const controlRequest = async (action, token, value, seq) => {
    const body = new URLSearchParams({csrf: script.dataset.csrf, action, lease: token});
    if (seq !== undefined) body.set('seq', seq);
    if (value !== undefined) body.set('value', value);
    const controller = new AbortController();
    // The web endpoint waits up to five seconds for the camera. Optical lens
    // motion can also delay a renewal queued behind the zoom operation.
    const timeout = window.setTimeout(() => controller.abort(), 6500);
    try {
      const response = await fetch('/live/control', {method: 'POST', headers: {'Content-Type': 'application/x-www-form-urlencoded'}, body, signal: controller.signal});
      const message = (await response.text()).trim();
      if (!response.ok) throw new Error(message || ('HTTP ' + response.status));
      return message;
    } finally { window.clearTimeout(timeout); }
  };
  const dropControl = () => {
    zoomWanted = null;
    const previous = lease; lease = ''; held = null; enable.checked = false; refreshControls();
    if (previous) fetch('/live/control', {method: 'POST', keepalive: true,
      body: new URLSearchParams({csrf: script.dataset.csrf, action: 'release', lease: previous})}).catch(() => {});
  };
  enable.addEventListener('change', async () => {
    enable.disabled = true;
    try {
      if (enable.checked) {
        const token = await controlRequest('acquire', '');
        if (!/^[0-9a-f]{32}$/.test(token)) throw new Error(L.unknownError);
        lease = token;
        if (leaving) dropControl();
        else controlStatus.textContent = L.manualEnabled;
      } else {
        zoomWanted = null;
        const previous = lease; lease = ''; held = null; refreshControls();
        if (previous) await controlRequest('release', previous);
        controlStatus.textContent = L.manualDisabled;
      }
    } catch (error) {
      dropControl(); controlStatus.textContent = L.controlFailed + error.message;
    } finally { enable.checked = !!lease; enable.disabled = false; refreshControls(); }
  });
  window.setInterval(async () => {
    if (!lease || renewing) return;
    const previous = lease; renewing = true;
    try { await controlRequest('renew', previous); }
    catch (error) { if (lease === previous) { dropControl(); controlStatus.textContent = L.controlFailed + error.message; } }
    finally { renewing = false; }
  }, 1000);
  window.addEventListener('pagehide', () => { leaving = true; stopSoftware(); dropControl(); });
  window.addEventListener('pageshow', event => { leaving = false; if (event.persisted) start(); });
  const sendControl = async (action, value) => {
    if (!lease) { controlStatus.textContent = L.enableFirst; return false; }
    const previous = lease;
    try {
      const message = await controlRequest(action, previous, value, action === 'center' ? ++sequence : undefined);
      controlStatus.textContent = message || L.commandSent;
      return lease === previous;
    } catch (error) {
      controlStatus.textContent = L.controlFailed + error.message; return false;
    }
  };
  const release = event => {
    if (!held || (event?.pointerId !== undefined && event.pointerId !== held.pointerId)) return;
    held = null;
    controlRequest('stop', lease, undefined, ++sequence).catch(error => {
      controlStatus.textContent = L.controlFailed + error.message;
    });
  };
  const pulse = async () => {
    if (!held || outstanding >= 4) return;
    const press = held;
    ++outstanding;
    try {
      await controlRequest(press.direction, lease, rate.value, ++sequence);
    } catch (error) {
      if (held === press) {
        release();
        controlStatus.textContent = L.controlFailed + error.message;
      }
    } finally { --outstanding; }
  };
  // Renew the camera's bounded pulse without waiting for a VPN round trip.
  let timer;
  document.querySelectorAll('[data-direction]').forEach(button => {
    button.addEventListener('pointerdown', event => {
      event.preventDefault();
      if (!lease || held) return;
      held = {direction: button.dataset.direction, pointerId: event.pointerId};
      button.setPointerCapture(event.pointerId);
      pulse();
      window.clearInterval(timer);
      timer = window.setInterval(() => {
        if (held) pulse(); else window.clearInterval(timer);
      }, 110);
    });
    button.addEventListener('lostpointercapture', release);
  });
  window.addEventListener('pointerup', release);
  window.addEventListener('pointercancel', release);
  window.addEventListener('blur', release);
  document.addEventListener('visibilitychange', () => { if (document.hidden) release(); });
  document.getElementById('live-center')?.addEventListener('click', () => sendControl('center'));
  rate?.addEventListener('input', () => {
    rateValue.textContent = Number(rate.value).toFixed(0) + '°/s';
    try { sessionStorage.setItem('camera.live.rate', rate.value); } catch (_) {}
  });
  zoom.addEventListener('pointerdown', () => { zoomEditing = true; });
  window.addEventListener('pointerup', () => { zoomEditing = false; });
  window.addEventListener('pointercancel', () => { zoomEditing = false; });
  zoom.addEventListener('blur', () => { zoomEditing = false; });
  zoom.addEventListener('input', () => {
    ++zoomGeneration;
    zoomValue.textContent = Number(zoom.value).toFixed(1) + 'x';
    if (asyncZoom) submitZoom();
  });
  const submitZoom = async () => {
    ++zoomGeneration;
    zoomWanted = Number(zoom.value).toFixed(1);
    if (zoomPending) return;
    zoomPending = true;
    try {
      // Coalesce quick keyboard/slider changes while a physical move is busy.
      while (zoomWanted !== null && lease) {
        const wanted = zoomWanted; zoomWanted = null;
        if (!await sendControl('zoom', wanted)) { zoomWanted = null; break; }
      }
    } finally {
      // Invalidate polls started during the move as well as those started
      // before it: a delayed response may arrive after zoomPending clears.
      ++zoomGeneration;
      zoomPending = false;
    }
  };
  // A committed change repeats the final input event. Synchronous cameras
  // wait for that commit; asynchronous cameras already received the target.
  zoom.addEventListener('change', () => { if (!asyncZoom) submitZoom(); });
  let attitudePending = false;
  const attitudeUnavailable = message => {
    if (!attitudeDial) return;
    attitudeRoll.textContent = attitudePitch.textContent = attitudeYaw.textContent = '—';
    attitudeRollRate.textContent = attitudePitchRate.textContent = attitudeYawRate.textContent = '—';
    attitudeWorld.style.transform = 'translateY(0) rotate(0)';
    attitudeHeading.style.transform = 'rotate(0)';
    attitudeDial.setAttribute('aria-label', L.attitudeUnavailable);
    attitudeStatus.textContent = message;
  };
  const refreshAttitude = async () => {
    if (attitudePending) return; attitudePending = true;
    const generation = zoomGeneration;
    try {
      const response = await fetch('/live/attitude.json', {cache: 'no-store'});
      if (!response.ok) throw new Error('HTTP ' + response.status);
      const data = await response.json();
      if (data.zoom !== null && Number.isFinite(data.zoom) && data.zoom >= 1 &&
          generation === zoomGeneration && !zoomEditing && !zoomPending) {
        // The encoder may report a quantized optical ratio just beyond the
        // command limit. Show the actual ratio and clamp only the slider thumb.
        zoom.value = Math.max(Number(zoom.min), Math.min(Number(zoom.max), data.zoom));
        zoomValue.textContent = data.zoom.toFixed(1) + 'x';
      }
      if (!attitudeDial) return;
      if (data.roll_deg === null || data.pitch_deg === null || data.yaw_deg === null) { attitudeUnavailable(L.attitudeUnavailable); return; }
      const roll = Number(data.roll_deg), pitch = Number(data.pitch_deg), yaw = Number(data.yaw_deg);
      attitudeRoll.textContent = roll.toFixed(1) + '°'; attitudePitch.textContent = pitch.toFixed(1) + '°'; attitudeYaw.textContent = yaw.toFixed(1) + '°';
      attitudeRollRate.textContent = data.roll_rate_dps === null ? '—' : Number(data.roll_rate_dps).toFixed(1) + '°/s';
      attitudePitchRate.textContent = data.pitch_rate_dps === null ? '—' : Number(data.pitch_rate_dps).toFixed(1) + '°/s';
      attitudeYawRate.textContent = data.yaw_rate_dps === null ? '—' : Number(data.yaw_rate_dps).toFixed(1) + '°/s';
      const pitchPixels = Math.max(-55, Math.min(55, pitch * 1.15));
      attitudeWorld.style.transform = 'translateY(' + pitchPixels + 'px) rotate(' + (-roll) + 'deg)';
      attitudeHeading.style.transform = 'rotate(' + yaw + 'deg)';
      attitudeDial.setAttribute('aria-label', L.attitudeLabel.replace('%s', roll.toFixed(1)).replace('%s', pitch.toFixed(1)).replace('%s', yaw.toFixed(1)));
      attitudeStatus.textContent = L.liveAttitude;
    } catch (error) { attitudeUnavailable(L.attitudeFailed + (error && error.message ? error.message : L.unknownError)); }
    finally { attitudePending = false; }
  };
  refreshAttitude(); window.setInterval(refreshAttitude, attitudeDial ? 250 : 1000);
})();
