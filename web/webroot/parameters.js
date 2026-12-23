(() => {
  const form = document.querySelector('form[action="/parameters"]');
  if (!form) return;
  const tablist = document.getElementById('parameter-tabs');
  const tabs = [...tablist.querySelectorAll('[role=tab]')];
  const panels = tabs.map(tab => document.getElementById(tab.getAttribute('aria-controls')));
  function selectTab(tab, focus = false) {
    if (!tabs.includes(tab)) tab = tabs[0];
    tabs.forEach((item, i) => {
      const selected = item === tab;
      item.setAttribute('aria-selected', String(selected));
      item.tabIndex = selected ? 0 : -1;
      panels[i].hidden = !selected;
    });
    const name = tab.id.slice(4);
    form.setAttribute('action', '/parameters#' + name);
    // Forms that post elsewhere also return to this tab.
    document.querySelectorAll('form[data-return-tab]').forEach(other =>
      other.setAttribute('action', other.getAttribute('action').split('#')[0] + '#' + name));
    try { history.replaceState(null, '', '#' + name); } catch (_) {}
    if (focus) tab.focus();
  }
  function reveal(field) {
    const panel = field.closest('.parameter-panel');
    selectTab(tabs[panels.indexOf(panel)]);
  }
  tabs.forEach((tab, index) => {
    tab.addEventListener('click', () => selectTab(tab));
    tab.addEventListener('keydown', event => {
      let next;
      if (event.key === 'ArrowRight') next = (index + 1) % tabs.length;
      else if (event.key === 'ArrowLeft') next = (index + tabs.length - 1) % tabs.length;
      else if (event.key === 'Home') next = 0;
      else if (event.key === 'End') next = tabs.length - 1;
      else return;
      event.preventDefault(); selectTab(tabs[next], true);
    });
  });
  panels.forEach(panel => panel.setAttribute('role', 'tabpanel'));
  tablist.hidden = false;
  const fromHash = () => selectTab(tabs.find(tab => tab.id === 'tab-' + location.hash.slice(1)));
  fromHash();
  window.addEventListener('hashchange', fromHash);
  // Keep the upload status and the Upload now button current while the tab is shown.
  const uploadStatus = document.getElementById('upload-status');
  const uploadNow = document.querySelector('button[form=upload-now]');
  if (uploadStatus && uploadNow) {
    let busy = false;
    setInterval(async () => {
      const element = document.getElementById('upload-status');
      if (busy || document.hidden || !element || element.closest('[hidden]')) return;
      busy = true;
      try {
        const response = await fetch('/upload-status', { credentials: 'same-origin', cache: 'no-store' });
        if (response.ok) {
          const text = await response.text();
          const newline = text.indexOf('\n');
          const holder = document.createElement('div');
          holder.innerHTML = text.slice(newline + 1);
          if (holder.firstElementChild && element.innerHTML !== holder.firstElementChild.innerHTML) {
            element.className = holder.firstElementChild.className;
            element.innerHTML = holder.firstElementChild.innerHTML;
          }
          uploadNow.disabled = ['none', 'disabled'].includes(text.slice(0, newline));
        }
      } catch (_) { /* try again next time */ }
      busy = false;
    }, 3000);
  }
  // Show the credentials of the selected cloud service, and only those.
  const uploadService = document.getElementById('upload_service');
  const credentialBlocks = [...document.querySelectorAll('.upload-credentials[data-service]')];
  if (uploadService && credentialBlocks.length) {
    const showCredentials = () => { for (const block of credentialBlocks) block.hidden = block.dataset.service !== uploadService.value; };
    uploadService.addEventListener('change', showCredentials);
    showCredentials();
  }
  // Saving or removing the credentials reloads the page; come back to their status line.
  const credentialForms = [...document.querySelectorAll('form[id^=upload-credentials]')];
  if (credentialForms.length) {
    for (const credentials of credentialForms)
      credentials.addEventListener('submit', () => { try { sessionStorage.setItem('scrollCredentials', '1'); } catch (_) {} });
    let again = false;
    try { again = sessionStorage.getItem('scrollCredentials') === '1'; sessionStorage.removeItem('scrollCredentials'); } catch (_) {}
    const status = document.querySelector('.upload-credentials:not([hidden]) .notice');
    if (again && status) status.scrollIntoView({ block: 'center' });
  }
  // Signing in to the cloud services (see web/APC_CloudSignIn.h). Each request answers with JSON: a state, and a
  // message for the page.
  const signInPost = async (path, csrf, fields = {}) => {
    const response = await fetch(path, {
      method: 'POST', credentials: 'same-origin', cache: 'no-store',
      headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
      body: new URLSearchParams({ csrf, ...fields }).toString(),
    });
    if (!response.ok) throw new Error('HTTP ' + response.status);
    return response.json();
  };
  // The service's status line, and how to put it back after a cancelled or failed sign-in.
  const signInStatus = id => {
    const status = document.getElementById(id);
    const before = { text: status.textContent, className: status.className };
    return {
      show: (text, failed) => { status.textContent = text; status.className = failed ? 'notice error' : 'notice'; },
      restore: () => { status.textContent = before.text; status.className = before.className; },
      // Signed in: this is now the status to go back to, and Sign out can be used.
      signedIn: signOutId => {
        before.text = status.textContent;
        before.className = status.className;
        document.getElementById(signOutId).hidden = false;
      },
    };
  };
  // Google Drive: the camera gets a code from Google, the user enters it at Google's page on any phone or computer,
  // and the camera asks Google every few seconds whether access was allowed.
  const googleButton = document.getElementById('google-sign-in');
  if (googleButton) {
    const steps = document.getElementById('google-sign-in-steps');
    const link = document.getElementById('google-sign-in-url');
    const code = document.getElementById('google-sign-in-code');
    const message = document.getElementById('google-sign-in-message');
    const status = signInStatus('upload-credentials-status');
    const csrf = document.querySelector('#upload-credentials input[name=csrf]').value;
    let timer = null;
    let attempt = ''; // which sign-in this page started: the camera ignores a page that was left open
    const finish = (text, failed) => {
      clearTimeout(timer);
      timer = null;
      steps.hidden = true;
      googleButton.disabled = false;
      if (text === null) status.restore(); else status.show(text, failed);
    };
    const poll = async interval => {
      let reply;
      const asked = attempt;
      try { reply = await signInPost('/upload-google-poll', csrf, { attempt }); } catch (error) { reply = { state: 'pending', message: L.googleFailed.replace('%s', error.message) }; }
      if (timer === null || asked !== attempt) return; // cancelled, or replaced by a new sign-in, while asking
      if (reply.state === 'pending') {
        message.textContent = reply.message || L.googleWaiting;
        timer = setTimeout(() => poll(interval), interval * 1000);
      } else if (reply.state === 'done') {
        finish(reply.message, false);
        status.signedIn('google-sign-out');
      } else {
        finish(reply.message || L.googleFailed.replace('%s', reply.state), true);
      }
    };
    googleButton.addEventListener('click', async () => {
      finish(null);
      googleButton.disabled = true;
      status.show(L.googleStarting, false);
      let reply;
      try { reply = await signInPost('/upload-google-start', csrf); } catch (error) { reply = { state: 'failed', message: L.googleFailed.replace('%s', error.message) }; }
      if (reply.state !== 'code') { finish(reply.message, true); return; }
      attempt = reply.attempt;
      status.restore();
      link.href = reply.url;
      link.textContent = reply.url;
      code.textContent = reply.code;
      message.textContent = L.googleWaiting;
      steps.hidden = false;
      googleButton.disabled = false;
      timer = setTimeout(() => poll(reply.interval), reply.interval * 1000);
      steps.scrollIntoView({ block: 'nearest' });
    });
    document.getElementById('google-sign-in-cancel').addEventListener('click', () => {
      signInPost('/upload-google-cancel', csrf, { attempt }).catch(() => {});
      finish(null);
    });
  }
  // Dropbox: the user opens Dropbox's sign-in page, clicks Allow and pastes back the code Dropbox shows; the camera
  // exchanges it for the token.
  const dropboxButton = document.getElementById('dropbox-sign-in');
  if (dropboxButton) {
    const steps = document.getElementById('dropbox-sign-in-steps');
    const link = document.getElementById('dropbox-sign-in-url');
    const code = document.getElementById('dropbox-sign-in-code');
    const message = document.getElementById('dropbox-sign-in-message');
    const finishButton = document.getElementById('dropbox-sign-in-finish');
    const status = signInStatus('upload-credentials-dropbox-status');
    const csrf = document.querySelector('#upload-credentials-dropbox input[name=csrf]').value;
    let attempt = '';
    const finish = (text, failed) => {
      steps.hidden = true;
      code.value = '';
      dropboxButton.disabled = false;
      finishButton.disabled = false;
      if (text === null) status.restore(); else status.show(text, failed);
    };
    dropboxButton.addEventListener('click', async () => {
      finish(null);
      dropboxButton.disabled = true;
      let reply;
      try { reply = await signInPost('/upload-dropbox-start', csrf); } catch (error) { reply = { state: 'failed', message: L.dropboxFailed.replace('%s', error.message) }; }
      dropboxButton.disabled = false;
      if (reply.state !== 'link') { finish(reply.message, true); return; }
      attempt = reply.attempt;
      link.href = reply.url;
      message.textContent = '';
      steps.hidden = false;
      steps.scrollIntoView({ block: 'nearest' });
    });
    const submit = async () => {
      if (finishButton.disabled) return; // already asking (Enter pressed again)
      if (!code.value.trim()) { message.textContent = L.dropboxNoCode; return; }
      finishButton.disabled = true;
      message.textContent = L.dropboxChecking;
      let reply;
      const asked = attempt;
      try { reply = await signInPost('/upload-dropbox-finish', csrf, { code: code.value.trim(), attempt }); } catch (error) { reply = { state: 'retry', message: L.dropboxFailed.replace('%s', error.message) }; }
      if (asked !== attempt) return; // a new sign-in was started while asking
      finishButton.disabled = false;
      if (reply.state === 'done') { finish(reply.message, false); status.signedIn('dropbox-sign-out'); }
      else if (reply.state === 'retry') message.textContent = reply.message;
      else finish(reply.message || L.dropboxFailed.replace('%s', reply.state), true);
    };
    finishButton.addEventListener('click', submit);
    // The box sits inside the parameters form: Enter finishes signing in rather than saving the parameters.
    code.addEventListener('keydown', event => { if (event.key === 'Enter') { event.preventDefault(); submit(); } });
    document.getElementById('dropbox-sign-in-cancel').addEventListener('click', () => {
      signInPost('/upload-dropbox-cancel', csrf, { attempt }).catch(() => {});
      finish(null);
    });
  }
  const fields = [...form.querySelectorAll('.field input, .field select')];
  const touched = new Set();
  let attempted = Boolean(document.querySelector('.notice.error'));
  const get = name => form.elements.namedItem(name);
  const value = name => get(name)?.value || '';
  for (const field of fields) {
    const error = document.createElement('div');
    error.id = field.id + '-error';
    error.className = 'field-error';
    error.hidden = true;
    field.setAttribute('aria-describedby', error.id);
    field.closest('.field').append(error);
  }
  const ipv4 = text => {
    const parts = text.split('.');
    return parts.length === 4 && parts.every(p => /^(0|[1-9][0-9]{0,2})$/.test(p) && Number(p) <= 255);
  };
  // Keep in step with apcam_video_uri_valid() in include/apcam/network.h.
  const videoUri = text => {
    const m = /^rtsps?:\/\/[a-zA-Z0-9._-]+(?::([0-9]{1,5}))?(?:\/.*)?$/.exec(text);
    return Boolean(m) && text.length < 160 && !/[^\x21-\x7e]|"/.test(text) &&
      (!m[1] || (Number(m[1]) >= 1 && Number(m[1]) <= 65535));
  };
  // Keep in step with apcam_uart_device_override_valid() in include/apcam/network.h.
  const uartDeviceOverride = text => text === '' || (text.length < 160 && (
    (/^\/dev\/[a-zA-Z0-9._\/-]+$/.test(text) && !text.includes('..')) ||
    (m => Boolean(m) && (m[1] === 'localhost' || ipv4(m[1])) && Number(m[2]) >= 1 && Number(m[2]) <= 65535)(/^(?:udp|tcp):\/\/([^:]+):([0-9]{1,5})$/.exec(text))));
  const number = text => text.split('.').reduce((v, n) => ((v << 8) | Number(n)) >>> 0, 0);
  const host = text => ipv4(text) && Number(text.split('.')[0]) > 0 && Number(text.split('.')[0]) !== 127 && Number(text.split('.')[0]) < 224;
  function invalid(field, message) {
    if (field) field.setCustomValidity(message || L.invalid.replace('%s', field.closest('.field').querySelector('label').textContent));
  }
  // Keep in step with apcam_upload_folder_valid() in include/apcam/network.h.
  const uploadFolder = text => text === '' || (text.length < 150 && !/^[-\/ ]| $/.test(text) && !/[^\x20-\x7e]|["\\:]/.test(text) &&
    text.split('/').every(part => part !== '' && part !== '.' && part !== '..'));
  function validate() {
    for (const field of fields) {
      field.setCustomValidity('');
      if (field.name.startsWith('proxy_') && ['text', 'password'].includes(field.type)) {
        if (/[^\x20-\x7e]|"/.test(field.value) || field.value.length > field.maxLength) invalid(field);
      }
      if (field.name === 'timezone' && /[\s\x00-\x1f\x7f]/.test(field.value)) invalid(field);
    }
    for (const name of ['proxy_host', 'network_interface', 'main_alias', 'sub_alias']) {
      if (!/^[a-zA-Z0-9_.-]*$/.test(value(name))) invalid(get(name));
    }
    if (get('network_uart_device_override') && !uartDeviceOverride(value('network_uart_device_override'))) invalid(get('network_uart_device_override'));
    if (value('network_video1_uri') && !videoUri(value('network_video1_uri'))) invalid(get('network_video1_uri'));
    const vpnID = value('network_vpn_network_id');
    if (get('network_vpn_enabled') && ((value('network_vpn_enabled') === 'true' && !vpnID) ||
        (vpnID && (!/^[0-9a-fA-F]{16}$/.test(vpnID) || /^0+$/.test(vpnID)))))
      invalid(get('network_vpn_network_id'));
    const parseAddress = text => {
      const parts = text.split('/');
      if (parts.length !== 2 || !host(parts[0]) || !/^([1-9]|[12][0-9]|3[0-2])$/.test(parts[1])) return null;
      const ip = number(parts[0]), prefix = Number(parts[1]), mask = (0xffffffff << (32 - prefix)) >>> 0;
      if (prefix < 31 && ((ip & ~mask) === 0 || (ip & ~mask) === (~mask >>> 0))) return null;
      return {ip, mask, prefix};
    };
    for (const name of ['network_primary_address', 'network_secondary_address']) {
      if (value(name) && !parseAddress(value(name))) invalid(get(name), L.address);
    }
    const primary = parseAddress(value('network_primary_address'));
    const secondary = parseAddress(value('network_secondary_address'));
    const gateway = value('network_gateway');
    if (primary && secondary && primary.ip === secondary.ip) invalid(get('network_secondary_address'), L.network);
    if (gateway) {
      if (!host(gateway)) invalid(get('network_gateway'));
      else {
        const g = number(gateway);
        const reachable = address => address && !((g ^ address.ip) & address.mask) &&
          (address.prefix >= 31 || ((g & ~address.mask) !== 0 && (g & ~address.mask) !== (~address.mask >>> 0)));
        if ((primary && g === primary.ip) || (secondary && g === secondary.ip) ||
            (primary && !reachable(primary) && !reachable(secondary)))
          invalid(get('network_gateway'), L.network);
      }
    }
    const reconnect = document.getElementById('network-reconnect');
    if (reconnect) reconnect.hidden = !primary || reconnect.dataset.sitl === 'true';
    if (primary) {
      const link = document.getElementById('network-link');
      const url = new URL(location.href);
      url.hostname = value('network_primary_address').split('/')[0];
      url.pathname = '/parameters'; url.search = ''; url.hash = 'network';
      link.href = url.href; link.textContent = url.href;
    }
    if (value('proxy_enabled') === 'true') {
      if (!value('proxy_host')) invalid(get('proxy_host'));
      if (value('proxy_signing') === 'true' && !value('proxy_signing_passphrase')) invalid(get('proxy_signing_passphrase'));
      const usedPorts = new Set();
      for (const n of [1, 2, 3]) {
        if (!get('proxy_video' + n + '_port')) continue;
        const port = Number(value('proxy_video' + n + '_port'));
        if (port && usedPorts.has(port)) invalid(get('proxy_video' + n + '_port'), L.ports);
        if (port) usedPorts.add(port);
        if (Number(value('proxy_video' + n + '_port')) && !value('proxy_video' + n + '_name')) invalid(get('proxy_video' + n + '_name'));
      }
    }
    if (!uploadFolder(value('upload_folder'))) invalid(get('upload_folder'));
    for (const field of fields) {
      const bad = !field.validity.valid && (attempted || touched.has(field));
      const error = document.getElementById(field.id + '-error');
      field.setAttribute('aria-invalid', String(bad));
      error.hidden = !bad;
      error.textContent = bad ? field.validationMessage : '';
    }
    tabs.forEach((tab, i) => tab.classList.toggle('has-error', Boolean(panels[i].querySelector('[aria-invalid=true]'))));
    return fields.find(field => !field.validity.valid);
  }
  for (const name of ['input', 'change']) form.addEventListener(name, event => {
    touched.add(event.target);
    validate();
  });
  form.addEventListener('submit', event => {
    if (event.submitter && event.submitter.name === 'survey_mode') return;
    attempted = true;
    const bad = validate();
    if (bad) {
      event.preventDefault();
      reveal(bad); bad.focus();
      bad.reportValidity();
      return;
    }
    const reconnect = document.getElementById('network-reconnect');
    const link = document.getElementById('network-link');
    if (event.submitter && event.submitter.value === 'save_restart' && reconnect && !reconnect.hidden &&
        new URL(link.href).hostname !== location.hostname) {
      // Keep the reconnect link visible if removing our address breaks the response.
      event.preventDefault();
      reveal(get('network_primary_address'));
      const body = new URLSearchParams(new FormData(form));
      body.set('action', 'save_restart');
      const buttons = [...form.querySelectorAll('button[type=submit]')];
      buttons.forEach(button => { button.disabled = true; });
      // Named submit buttons shadow form.action; read the HTML attribute.
      const endpoint = form.getAttribute('action').split('#')[0];
      fetch(endpoint, {method: 'POST', body, signal: AbortSignal.timeout(45000)})
        .then(response => response.text()).then(page => {
          document.open(); document.write(page); document.close();
        }).catch(() => {
          const notice = document.createElement('p');
          notice.className = 'notice error'; notice.textContent = L.connectionLost;
          reconnect.before(notice);
          buttons.forEach(button => { button.disabled = false; });
        });
    }
  });
  // Run our checks before native submission so dependent fields are checked too.
  form.noValidate = true;
  const bad = validate();
  if (attempted && bad) { reveal(bad); bad.focus(); }
  const captureStatus = document.getElementById('network-capture-status');
  async function refreshCapture() {
    if (captureStatus && !document.getElementById('parameters-network').hidden && !document.hidden) {
      try {
        const response = await fetch('/network-capture-status', {
          cache: 'no-store', headers: {Accept: 'application/json'}, signal: AbortSignal.timeout(5000)
        });
        if (response.status === 401) { captureStatus.hidden = true; return; }
        if (!response.ok) throw new Error('capture status unavailable');
        const status = await response.json();
        captureStatus.hidden = !status.available;
        captureStatus.classList.toggle('error', status.error);
        captureStatus.querySelector('span').textContent = status.message;
      } catch (_) {
        captureStatus.hidden = true;
      }
    }
    if (captureStatus) setTimeout(refreshCapture, 2000);
  }
  refreshCapture();
})();

(() => {
  const status = document.getElementById('survey-status');
  if (!status) return;
  async function poll() {
    try {
      const response = await fetch('/survey/status', {cache: 'no-store'});
      if (!response.ok) throw new Error('Status unavailable');
      const s = await response.json();
      status.textContent = `${s.state}\nCaptured: ${s.captured || 0}  Skipped: ${s.skipped || 0}  Unsettled: ${s.unsettled || 0}\nLeg: ${s.leg || 0}  Cycle: ${s.cycle || 0}  Position: ${s.slot || 0}/${s.positions || 9}\nSweep: ${s.cycle_seconds || 0}s  Row spacing: ${s.row_spacing_m || 0}m\nNominal along-track overlap: ${s.nominal_overlap_pct || 0}%  Path: ${s.path_source || "ground track"}  Terrain: ${s.terrain_source || "flight controller"}  Report age: ${s.terrain_age_ms || 0}ms`;
    } catch (e) { status.textContent = e.message; }
    setTimeout(poll, 1000);
  }
  poll();
})();

(() => {
  const button = document.getElementById('terrain-upload');
  if (!button) return;
  button.addEventListener('click', () => {
    const file = document.getElementById('terrain-file').files[0];
    const status = document.getElementById('terrain-upload-status');
    if (!file) { status.textContent = 'Choose a terrain ZIP first.'; return; }
    if (file.size > 512 * 1024 * 1024) { status.textContent = 'ZIP exceeds 512 MiB.'; return; }
    const request = new XMLHttpRequest();
    request.open('POST', '/survey/terrain');
    request.setRequestHeader('Content-Type', 'application/octet-stream');
    request.setRequestHeader('X-CSRF-Token', document.querySelector('input[name=csrf]').value);
    button.disabled = true;
    request.upload.onprogress = event => {
      if (event.lengthComputable) status.textContent = `Uploading terrain: ${Math.round(100 * event.loaded / event.total)}%`;
    };
    request.upload.onload = () => { status.textContent = 'Validating and installing terrain on SD card…'; };
    request.onload = () => { status.textContent = request.responseText; };
    request.onerror = () => { status.textContent = 'Terrain upload connection failed.'; };
    request.onloadend = () => { button.disabled = false; };
    status.textContent = 'Uploading terrain…';
    // Send the File directly; never read it into a browser-sized ArrayBuffer.
    request.send(file);
  });
})();

(() => {
  const pattern = document.getElementById('survey_pattern');
  if (!pattern) return;
  const descriptions = {
    both: 'Front-left → front-centre → front-right → down-right → down-centre → down-left → rear-left → rear-centre → rear-right.',
    left_right: 'Left → right, repeating. No centre or fore/aft views. Forward and rear distance settings are unused.',
    fore_aft: 'Front-centre → rear-centre, repeating. No centre or lateral views.',
    fore_only: 'Straight ahead: far → middle → near, at 3×, 2× and 1× forward distance, rounded to ground rows. Three pitch angles with no lateral sweep. Rear distance is unused.',
    fore_wide: 'Forward row: left → centre → right, repeating. Rear distance is unused.',
    port: 'Left side: fore-left → left → rear-left, repeating. Uses forward and rear distances.',
    starboard: 'Right side: fore-right → right → rear-right, repeating. Uses forward and rear distances.',
    aft_only: 'Straight behind: near → middle → far, at 1×, 2× and 3× rear distance (rounded to ground rows with fixed-row aiming). Three pitch angles with no lateral sweep. Forward distance is unused.'
  };
  function update() {
    document.getElementById('survey-pattern-description').textContent = descriptions[pattern.value];
    document.getElementById('survey-pattern-grid').hidden = pattern.value !== 'both';
  }
  pattern.addEventListener('change', update);
  update();
})();

(() => {
  const gap = document.getElementById('detect_gap');
  if (!gap) return;
  // DET_GAP is in steps of 0.25 °C.
  const degrees = document.createElement('output');
  degrees.id = 'detect-gap-degrees';
  degrees.className = 'help';
  degrees.style.display = 'block';
  gap.after(degrees);
  function update() {
    degrees.textContent = /^[0-9]+$/.test(gap.value) ? `= ${(Number(gap.value) * 0.25).toFixed(2)} °C` : '';
  }
  gap.addEventListener('input', update);
  update();
})();

(() => {
  const output = document.getElementById('vpn-status');
  if (!output) return;
  async function refreshVPN() {
    if (document.hidden || document.getElementById('parameters-network').hidden) return;
    try {
      const response = await fetch('/vpn-status', {cache: 'no-store', signal: AbortSignal.timeout(5000)});
      if (!response.ok) throw new Error('status unavailable');
      const status = await response.json();
      output.textContent = ['VPN: ' + status.message, status.node, status.networks].filter(Boolean).join('\n');
    } catch (_) { output.textContent = 'VPN: status unavailable'; }
  }
  refreshVPN();
  setInterval(refreshVPN, 3000);
})();

(() => {
  const gyro = document.getElementById('gyro-calibrate');
  if (gyro) gyro.addEventListener('click', async () => {
    if (!window.confirm(gyro.dataset.confirm)) return;
    gyro.disabled = true;
    const output = document.getElementById('gyro-result');
    output.textContent = '';
    try {
      const csrf = gyro.form.querySelector('input[name=csrf]').value;
      let response = await fetch('/gyro/calibrate', {
        method: 'POST', body: new URLSearchParams({csrf}), redirect: 'error',
      });
      const run = response.headers.get('X-Gyro-Run');
      for (let i = 0; i < 35; i++) {
        if (!run || response.headers.get('X-Gyro-Run') !== run) throw new Error();
        if (!response.headers.get('content-type')?.startsWith('text/plain')) throw new Error();
        output.textContent = await response.text();
        if (response.status !== 202) return;
        await new Promise(resolve => setTimeout(resolve, 500));
        response = await fetch('/gyro/status', {cache: 'no-store', redirect: 'error'});
      }
      output.textContent = gyro.dataset.failed;
    } catch (_) {
      output.textContent = gyro.dataset.failed;
    } finally {
      gyro.disabled = false;
    }
  });

  const controls = document.getElementById('cal-controls');
  if (!controls) return;
  const report = document.getElementById('cal-report');
  const axes = 'forward-right-down; R_true = R_reported * exp([roll,tilt,pan]); hfov spans full active image edges';
  const names = ['roll', 'tilt', 'pan', 'focal', 'id'];
  const mountAxes = ['roll', 'pitch', 'yaw'];
  const clearMount = document.getElementById('cal-clear-mount');
  const supported = new Map([...controls.querySelectorAll('[data-lens]')].map(el => [el.dataset.lens, el.dataset]));
  const field = (lens, key) => document.getElementById('cal_' + lens + '_' + key);
  const valid = (v, lo, hi) => Number.isFinite(v) && v >= lo && v <= hi;
  function requireValue(ok) {
    if (!ok) throw new Error(controls.dataset.error);
  }
  const quantize = v => Math.sign(v) * Math.round(Math.abs(v));
  function crc32(text) {
    let crc = -1;
    for (const byte of new TextEncoder().encode(text)) {
      crc ^= byte;
      for (let bit = 0; bit < 8; bit++) crc = (crc >>> 1) ^ ((crc & 1) ? 0xedb88320 : 0);
    }
    return ~crc >>> 0;
  }
  const lensId = (lens, values) => (crc32(JSON.stringify([lens, ...values])) & 0x7fffffff) || 1;
  function canonical(value) {
    if (value && typeof value === 'object' && !Array.isArray(value))
      return Object.fromEntries(Object.keys(value).sort().map(k => [k, canonical(value[k])]));
    return Array.isArray(value) ? value.map(canonical) : value;
  }
  function nominal(lens, optical, digital) {
    const d = supported.get(lens);
    requireValue(valid(optical, 1, +d.optical) && valid(digital, 1, +d.digital));
    const thermal = lens === 'thermal' && document.getElementById('thermal_hfov_cd');
    const base = thermal ? Number(thermal.value) / 100 : +d.hfov;
    const tan = deg => Math.tan(deg * Math.PI / 360);
    const ratio = +d.optical === 1 ? 1 : 1 + (tan(base) / tan(+d.tele) - 1) * (optical - 1) / (+d.optical - 1);
    return Math.atan(tan(base) / (ratio * digital)) * 360 / Math.PI;
  }
  let filling = false;
  function fill(lens, values) {
    filling = true;
    try {
      const keys = lens === 'mount' ? mountAxes : names;
      keys.forEach((key, i) => {
        const input = field(lens, key);
        input.value = values[i];
        input.dispatchEvent(new Event('change', {bubbles:true}));
      });
    } finally { filling = false; }
  }
  for (const lens of supported.keys()) {
    field(lens, 'id').readOnly = true;
    for (const key of names.slice(0,4)) {
      const edited = () => { if (!filling) { field(lens, 'id').value = 0; report.textContent = ''; } };
      field(lens,key).addEventListener('input',edited);
      field(lens,key).addEventListener('change',edited);
    }
  }
  if (clearMount) {
    for (const key of mountAxes)
      field('mount',key).addEventListener('input', () => { report.textContent = ''; });
  }
  function load(doc) {
    requireValue(typeof doc?.tool?.name === 'string' && typeof doc.tool.version === 'string' &&
      Number.isFinite(Date.parse(doc.created_utc)) && (doc.camera_id === null || typeof doc.camera_id === 'string'));
    requireValue(doc?.schema === 'apcg.calibration.v1' && doc.camera_model === controls.dataset.model &&
      doc.axes === axes && doc.semantics === 'total' && Number.isInteger(doc.id) && valid(doc.id,0,0xffffffff) &&
      doc.lenses && typeof doc.lenses === 'object' && !Array.isArray(doc.lenses));
    const pending = [], messages = [];
    if ('mount_deg' in doc) {
      requireValue(clearMount);
      const angles = mountAxes.map(k => doc.mount_deg?.[k]);
      requireValue(angles.every(v => valid(v,-30,30)));
      pending.push(['mount', angles.map(v => quantize(v*100)/100)]);
      messages.push(mountAxes.map((k,i) => k + ' ' + quantize(angles[i]*100)/100 + '°').join(', '));
    }
    for (const [lens, entry] of Object.entries(doc.lenses)) {
      requireValue(['wide','zoom','thermal'].includes(lens) && ['ok','caution'].includes(entry?.status) &&
        Array.isArray(entry.reasons) && entry.reasons.every(v => typeof v === 'string'));
      requireValue(Number.isInteger(entry.image?.width) && entry.image.width > 0 &&
        Number.isInteger(entry.image?.height) && entry.image.height > 0 &&
        [0,90,180,270].includes(entry.image.rotation_deg));
      if (doc.tool.name !== 'camera-export') requireValue(entry.nominal_hfov_deg > 0 &&
        typeof entry.model?.name === 'string' && Array.isArray(entry.model.params) &&
        entry.model.params.length && entry.model.params.every(Number.isFinite) && entry.evidence);
      const trim = names.slice(0,3).map(k => entry.trim_deg?.[k]);
      requireValue(trim.every(v => valid(v,-30,30)) && valid(entry.focal_scale,0.9,1.1) &&
        valid(entry.nominal_hfov_deg,0,179.999999) && Number.isFinite(entry.fitted_zoom) && entry.fitted_zoom >= 1 &&
        Number.isFinite(entry.digital_zoom) && entry.digital_zoom >= 1);
      const values = [...trim.map(v => quantize(v*100)), quantize(entry.focal_scale*10000)];
      requireValue(entry.id === lensId(lens,values));
      if (supported.has(lens)) {
        const baseline = nominal(lens,entry.fitted_zoom,entry.digital_zoom);
        requireValue((baseline > 0 || entry.nominal_hfov_deg === 0) && Math.abs(baseline-entry.nominal_hfov_deg) <= 0.02);
        pending.push([lens,[...values.slice(0,3).map(v => v/100),values[3],entry.id]]);
      }
      messages.push(lens + ' — ' + [entry.status,...entry.reasons].join('; '));
      const scores = entry.evidence?.holdout?.ground_m;
      if (scores) {
        messages.push(controls.dataset.result);
        for (const k of ['centre','corners']) {
          const {before,after} = scores[k];
          const numbers = [before.median,before.p90,after.median,after.p90];
          // null: no held-out ray of that kind hit the ground
          requireValue(numbers.every(v => v === null || (Number.isFinite(v) && v >= 0)));
          if (numbers.includes(null)) { messages.push(k + ' —'); continue; }
          const [a,b,c,d] = numbers.map(v => v.toFixed(2));
          messages.push(k + ' ' + a + ' / ' + b + ' → ' + c + ' / ' + d);
        }
      }
    }
    requireValue(pending.length);
    for (const [lens,values] of pending) fill(lens,values);
    report.textContent = messages.join('\n');
  }
  let selection = 0;
  document.getElementById('cal-file').addEventListener('change', async event => {
    const file = event.target.files[0], generation = ++selection;
    if (!file) return;
    try {
      requireValue(file.size > 0 && file.size <= 4*1024*1024);
      const text = await file.text();
      if (generation === selection) load(JSON.parse(text));
    } catch (_) {
      if (generation === selection) report.textContent = controls.dataset.error;
    }
    if (generation === selection) event.target.value = '';
  });
  controls.querySelectorAll('.cal-clear').forEach(button => button.addEventListener('click', () => {
    ++selection;
    fill(button.dataset.lens,[0,0,0,10000,0]);
    report.textContent = '';
  }));
  clearMount?.addEventListener('click', () => {
    ++selection;
    fill('mount',[0,0,0]);
    report.textContent = '';
  });
  function readValue(group, key) {
    const el = field(group,key);
    requireValue(el.checkValidity() && Number.isFinite(el.valueAsNumber));
    return el.valueAsNumber;
  }
  document.getElementById('cal-download').addEventListener('click', () => {
    try {
      const lenses = {};
      for (const [lens,d] of supported) {
        // The lens ID still covers the integer trim_cd and focal_e4 in recordings.
        const v = names.slice(0,3).map(k => quantize(readValue(lens,k)*100));
        v.push(readValue(lens,'focal'));
        lenses[lens] = {id:lensId(lens,v),status:'caution',reasons:[controls.dataset.manual],
          trim_deg:{roll:v[0]/100,tilt:v[1]/100,pan:v[2]/100},focal_scale:v[3]/10000,
          nominal_hfov_deg:nominal(lens,1,1),fitted_zoom:1,digital_zoom:1,
          image:{width:+d.width,height:+d.height,rotation_deg:0}};
      }
      const mount_deg = clearMount ?
        Object.fromEntries(mountAxes.map(k => [k, readValue('mount',k)])) : undefined;
      const payload = mount_deg ? {lenses,mount_deg} : lenses;
      const doc = {schema:'apcg.calibration.v1',id:crc32(JSON.stringify(canonical(payload)).replace(/[^\x00-\x7f]/g, c =>
          '\\u'+c.charCodeAt(0).toString(16).padStart(4,'0'))),semantics:'total',
        axes,created_utc:new Date().toISOString(),tool:{name:'camera-export',version:'1'},
        camera_model:controls.dataset.model,camera_id:null,lenses,mount_deg};
      const link = document.createElement('a');
      link.href = URL.createObjectURL(new Blob([JSON.stringify(doc,null,2)+'\n'],{type:'application/json'}));
      link.download = doc.camera_model+'-calibration.json';
      link.click();
      setTimeout(() => URL.revokeObjectURL(link.href),1000);
    } catch (_) { report.textContent = controls.dataset.error; }
  });
})();

(() => {
  const box = document.getElementById('flow-status');
  if (!box) return;
  const $ = id => document.getElementById(id);
  const dot = $('flow-dot'), state = $('flow-state'), arrow = $('flow-arrow'), tip = $('flow-tip');
  const values = ['flow-rate', 'flow-xy', 'flow-rxy', 'flow-quality'].map($);
  const labels = {running: L.flowRunning, stopped: L.flowStopped, not_down: L.flowNotDown, no_frames: L.flowNoFrames};
  const dash = '\u2013';
  const point = (x, y) => {
    arrow.setAttribute('x2', x); arrow.setAttribute('y2', y);
    tip.setAttribute('cx', x); tip.setAttribute('cy', y);
  };
  const show = s => {
    if (!(s.state in labels)) {
      dot.dataset.state = 'unknown'; state.textContent = L.flowUnavailable;
      values.forEach(v => { v.textContent = dash; });
      tip.style.visibility = 'hidden'; point(0, 0);
      return;
    }
    const running = s.state === 'running', noFc = !s.flight_controller;
    dot.dataset.state = running && !noFc ? 'running' : s.state === 'stopped' ? 'stopped' : 'warning';
    state.textContent = labels[s.state] + (running && noFc ? ' (' + L.flowNoFc + ')' : '');
    const sample = s.have_sample;
    values[0].textContent = s.rate_hz.toFixed(1) + ' Hz';
    values[1].textContent = sample ? s.flow_x + ' / ' + s.flow_y : dash;
    values[2].textContent = sample ? s.rate_x.toFixed(3) + ' / ' + s.rate_y.toFixed(3) : dash;
    values[3].textContent = sample ? s.quality + ' / 255' : dash;
    const length = sample ? Math.hypot(s.flow_x, s.flow_y) : 0;
    const scale = length ? Math.min(46, 4.6 * length) / length : 0;
    point((s.flow_x * scale).toFixed(1), (s.flow_y * scale).toFixed(1));
    tip.style.visibility = sample ? 'visible' : 'hidden';
  };
  async function poll() {
    if (!document.hidden && !box.closest('.parameter-panel').hidden) {
      try {
        const response = await fetch('/optical_flow/status', {cache: 'no-store'});
        if (!response.ok) throw new Error('HTTP ' + response.status);
        show(await response.json());
      } catch (_) { show({}); }
    }
    setTimeout(poll, 500);
  }
  poll();
})();
