(() => {
  const script = document.currentScript;
  const L = GimbalText;
  const byId = id => document.getElementById(id);
  const statusCard = byId('gimbal-status');
  const controlLine = byId('gimbal-control');
  const settings = byId('gimbal-parameters');

  const show = (id, text, stale) => {
    const cell = byId(id);
    cell.textContent = text === null ? L.unavailable : text + (stale ? ' (' + L.stale + ')' : '');
  };
  const seconds = age => (age / 1000).toFixed(1) + ' s';
  const describe = group => group.freshness === 'unavailable' ? L.unavailable :
    (group.freshness === 'stale' ? L.stale : L.fresh) + ', ' + seconds(group.age_ms);
  const render = data => {
    const stale = data.freshness === 'stale';
    const state = data.state === null ? null : data.state + (data.mode === null ? '' : ' / ' + data.mode);
    if (statusCard) {
      const pose = data.pose;
      show('gimbal-version', data.gimbal_version, stale);
      show('gimbal-mode', state, stale);
      show('gimbal-owner', data.control_owner, stale);
      show('gimbal-pose', pose.roll_deg === null ? null : L.pose.replace('%s', pose.roll_deg.toFixed(1))
        .replace('%s', pose.pitch_deg.toFixed(1)).replace('%s', pose.yaw_deg.toFixed(1)), pose.freshness === 'stale');
      show('gimbal-health', data.health, stale);
      show('gimbal-faults', data.faults === null ? null : data.faults.join(', ') || L.none, stale);
      byId('gimbal-freshness').textContent = describe(data);
    }
    if (controlLine) controlLine.textContent = L.owner + ': ' + (data.control_owner ?? L.unavailable) +
      ' · ' + L.mode + ': ' + (state ?? L.unavailable) + (stale ? ' (' + L.stale + ')' : '');
  };
  const unreachable = {freshness: 'unavailable', gimbal_version: null, state: null, mode: null, control_owner: null,
    health: null, faults: null, pose: {roll_deg: null, freshness: 'unavailable'}};
  let last = null, received = 0, pending = false;
  const refresh = async () => {
    if (pending) return;
    pending = true;
    const controller = new AbortController();
    const timeout = window.setTimeout(() => controller.abort(), 3000);
    try {
      const response = await fetch('/gimbal/status.json', {cache: 'no-store', signal: controller.signal});
      if (!response.ok) throw new Error('HTTP ' + response.status);
      last = await response.json();
      received = performance.now();
      render(last);
    } catch (_) {
      // Keep the last readings, but never present them as current.
      const waited = performance.now() - received;
      const age = group => group.freshness === 'unavailable' ? group :
        {...group, freshness: 'stale', age_ms: Math.round(group.age_ms + waited)};
      render(last ? {...age(last), pose: age(last.pose)} : unreachable);
    } finally { window.clearTimeout(timeout); pending = false; }
  };
  if (statusCard || controlLine) { refresh(); window.setInterval(refresh, 1000); }

  if (!settings) return;
  const notice = byId('gimbal-parameters-status');
  const list = byId('gimbal-parameters-list');
  const save = async (name, value, request) => {
    const body = new URLSearchParams({csrf: script.dataset.csrf, request, name, value});
    const response = await fetch('/gimbal/parameters', {method: 'POST', body});
    return response.json();
  };
  const row = item => {
    const field = document.createElement('div');
    field.className = 'field';
    const label = document.createElement('label');
    const input = document.createElement('input');
    input.id = 'gimbal-param-' + item.name;
    label.htmlFor = input.id;
    label.textContent = item.name;
    input.type = 'number';
    input.min = item.min;
    input.max = item.max;
    input.step = item.type === 'integer' ? 1 : 'any';
    input.value = item.value;
    input.disabled = !item.writable;
    const help = document.createElement('p');
    help.className = 'help';
    help.textContent = item.min + ' … ' + item.max + (item.unit ? ' ' + item.unit : '') +
      ' (' + L.default + ' ' + item.default + ')' + (item.writable ? '' : ' · ' + L.readOnly);
    const result = document.createElement('output');
    field.append(label, input, help);
    if (item.writable) {
      const button = document.createElement('button');
      button.type = 'button';
      button.textContent = L.save;
      let unconfirmed = null; // a retry of the same value keeps its request number
      button.addEventListener('click', async () => {
        const value = input.value;
        if (!input.reportValidity() || value === '') { result.textContent = L.invalid; return; }
        if (unconfirmed?.value !== value) {
          unconfirmed = {value, request: crypto.getRandomValues(new Uint32Array(1))[0] || 1};
        }
        button.disabled = true;
        result.textContent = L.saving;
        try {
          let reply;
          try { reply = await save(item.name, value, unconfirmed.request); }
          catch (_) { reply = await save(item.name, value, unconfirmed.request); }
          if (reply.parameter) input.value = reply.parameter.value;
          result.textContent = reply.ok ? L.saved + ' ' + reply.parameter.value : reply.message;
          if (reply.ok || !['no_answer', 'camera_unavailable'].includes(reply.error)) unconfirmed = null;
        } catch (_) { result.textContent = L.noAnswer; }
        finally { button.disabled = false; }
      });
      field.append(button);
    }
    field.append(result);
    return field;
  };
  let loading = false;
  const load = async () => {
    if (!settings.open || loading) return;
    loading = true;
    notice.textContent = '…';
    try {
      const response = await fetch('/gimbal/parameters.json', {cache: 'no-store'});
      const data = await response.json();
      list.replaceChildren(...data.parameters.map(row));
      notice.textContent = data.available ? '' : data.message;
    } catch (_) {
      list.replaceChildren();
      notice.textContent = L.noAnswer;
    } finally { loading = false; }
  };
  settings.addEventListener('toggle', load);
  load();
})();
