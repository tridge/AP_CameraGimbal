"""Check the rendered parameter form in an isolated headless Chrome profile."""
import html
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


CHECKS = r"""
(async () => {
  const result = document.createElement('pre');
  result.id = 'browser-test-result';
  document.body.append(result);
  try {
    const form = document.querySelector('form[action^="/parameters"]');
    const field = name => form.elements.namedItem(name);
    const original = Object.fromEntries(new FormData(form));
    const assert = (ok, message) => { if (!ok) throw new Error(message); };
    const tabs = [...document.querySelectorAll('#parameter-tabs [role=tab]')];
    const panels = [...form.querySelectorAll('.parameter-panel')];
    assert(tabs.length === 7 && panels.length === 7, 'seven parameter tabs');
    const active = () => tabs.find(tab => tab.getAttribute('aria-selected') === 'true');
    const switchTo = name => document.getElementById('tab-' + name).click();
    assert(active().id === 'tab-system', 'default System tab');
    assert(panels.filter(panel => !panel.hidden).length === 1, 'one visible panel');
    const categories = {timezone: 'system', orientation: 'system', mavlink_system_id: 'system',
      network_vpn_enabled: 'network', network_vpn_provider: 'network', network_vpn_network_id: 'network', network_capture: 'network', mavlink_tcp_port: 'network', network_primary_address: 'network', network_secondary_address: 'network',
      brightness: 'video', autorecord: 'video', main_resolution: 'video',
      proxy_host: 'supportproxy', proxy_video1_port: 'supportproxy', survey_lens: 'survey', survey_photo: 'survey', survey_overlap: 'survey',
      detect_enable: 'detection', detect_gap: 'detection', detect_log: 'detection'};
    for (const [name, category] of Object.entries(categories)) {
      assert(field(name).closest('.parameter-panel').id === 'parameters-' + category, 'wrong category: ' + name);
    }
    switchTo('calibration');
    const click = id => document.getElementById(id).click();
    const gyro = document.getElementById('gyro-calibrate');
    assert(gyro.type === 'button' && !gyro.closest('.parameter-panel').hidden, 'gyro action in calibration tab');
    const savedFetch = window.fetch;
    const savedConfirm = window.confirm;
    const gyroRequests = [];
    window.fetch = async (url, options) => {
      if (!url.startsWith('/gyro/')) return new Response('', {status: 503});
      gyroRequests[gyroRequests.length] = [url, options];
      return new Response(gyroRequests.length % 2 ? 'Running' : 'Saved',
                          {status: gyroRequests.length % 2 ? 202 : 200,
                           headers: {'X-Gyro-Run': gyroRequests.length === 4 ? 'next' : 'first'}});
    };
    window.confirm = () => false;
    gyro.click();
    assert(!gyroRequests.length && !gyro.disabled, 'cancel must not start gyro calibration');
    window.confirm = () => true;
    gyro.click();
    gyro.click();
    assert(gyro.disabled && gyroRequests.length === 1 && gyroRequests[0][0] === '/gyro/calibrate' &&
      gyroRequests[0][1].method === 'POST' && gyroRequests[0][1].body.get('csrf') === field('csrf').value,
      'single CSRF-protected gyro action');
    await new Promise(resolve => setTimeout(resolve, 650));
    assert(!gyro.disabled && gyroRequests.length === 2 && gyroRequests[1][0] === '/gyro/status' &&
      document.getElementById('gyro-result').textContent === 'Saved', 'gyro result');
    // Another user starts a new run between the POST and the next status.
    gyro.click();
    await new Promise(resolve => setTimeout(resolve, 650));
    assert(!gyro.disabled && gyroRequests.length === 4 &&
      document.getElementById('gyro-result').textContent === gyro.dataset.failed, 'ignore another calibration result');
    window.fetch = savedFetch;
    window.confirm = savedConfirm;
    const input = document.getElementById('cal-file');
    let exported;
    URL.createObjectURL = blob => { exported = blob; return 'blob:test'; };
    HTMLAnchorElement.prototype.click = () => {};
    const mount = () => ['roll','pitch','yaw'].map(k => +field('cal_mount_'+k).value).join(',');
    assert(mount() === '0,-5,0','saved mount');
    field('cal_mount_roll').value = 1.23;
    field('cal_mount_yaw').value = -0.45;
    field('cal_zoom_pan').value = -1.05;
    click('cal-download');
    const doc = JSON.parse(await exported.text());
    assert(doc.tool.name === 'camera-export' && doc.lenses.zoom.trim_deg.pan === -1.05 &&
      doc.lenses.zoom.id === 177067473, 'export values');
    assert(doc.mount_deg.roll === 1.23 && doc.mount_deg.pitch === -5 && doc.mount_deg.yaw === -0.45,
           'export mount in degrees');
    const load = async obj => {
      const file = new File(['test'],'calibration.json');
      file.text = async () => JSON.stringify(obj);
      Object.defineProperty(input,'files',{configurable:true,value:[file]});
      input.dispatchEvent(new Event('change'));
      await Promise.resolve();
    };
    document.querySelector('.cal-clear[data-lens=zoom]').click();
    assert(field('cal_zoom_pan').value === '0' && field('cal_zoom_id').value === '0','clear');
    click('cal-clear-mount');
    assert(mount() === '0,0,0','clear mount');
    doc.lenses.zoom.evidence = {holdout:{ground_m:Object.fromEntries(['centre','corners'].map(k =>
      [k,{before:{median:6.25,p90:12.5},after:{median:3.25,p90:7.5}}]))}};
    await load(doc);
    assert(document.getElementById('cal-report').textContent.includes('6.25 / 12.50 → 3.25 / 7.50'),'held-out scores');
    const none = {median:null,p90:null};
    await load({...doc,lenses:{...doc.lenses,zoom:{...doc.lenses.zoom,evidence:{holdout:{ground_m:{
      centre:doc.lenses.zoom.evidence.holdout.ground_m.centre,corners:{before:none,after:none}}}}}}});
    assert(document.getElementById('cal-report').textContent.includes('corners —'),'corners without ground hits');
    assert(+field('cal_zoom_id').value === doc.lenses.zoom.id && +field('cal_zoom_pan').value === -1.05,'round trip');
    assert(mount() === '1.23,-5,-0.45','combined round trip');
    click('cal-clear-mount');
    const {mount_deg, ...legacy} = doc;
    await load(legacy);
    assert(mount() === '0,0,0','lens-only file changed mount');
    await load({...doc,lenses:{},mount_deg:{roll:-30,pitch:0,yaw:30}});
    assert(mount() === '-30,0,30','mount limits');
    await load(MOUNT_EXAMPLE);
    assert(mount() === '0,-5,0' && +field('cal_zoom_id').value === doc.lenses.zoom.id,'mount example');
    await load({...doc,lenses:{},mount_deg:{roll:-0.125,pitch:-5,yaw:0}});
    assert(mount() === '-0.13,-5,0' && +field('cal_zoom_id').value === doc.lenses.zoom.id,
           'mount-only load or rounding');
    field('cal_zoom_pan').value = 15.25;
    field('cal_zoom_pan').dispatchEvent(new Event('input',{bubbles:true}));
    assert(+field('cal_zoom_id').value === 0,'manual ID');
    for (const bad of [{...doc,mount_deg:{...mount_deg,pitch:-30.001}}, {...doc,mount_deg:null},
                       {...doc,mount_deg:{roll:0,yaw:0}}, {...doc,mount_deg:{...mount_deg,roll:'1'}},
                       {...doc,camera_model:'wrong'}, {...doc,lenses:{...doc.lenses,thermal:{...doc.lenses.thermal,id:0}}},
                       {...doc,lenses:{...doc.lenses,thermal:{...doc.lenses.thermal,nominal_hfov_deg:4}}}]) {
      await load(bad);
      assert(mount() === '-0.13,-5,0' && +field('cal_zoom_pan').value === 15.25 &&
             document.getElementById('cal-report').textContent.includes('Invalid'),
             'invalid file changed a lens');
    }
    document.querySelector('.cal-clear[data-lens=zoom]').click();
    click('cal-clear-mount');
    field('cal_mount_pitch').value = original.cal_mount_pitch;
    switchTo('detection');
    const gap = field('detect_gap'), degrees = document.getElementById('detect-gap-degrees');
    assert(degrees.textContent === '= ' + (Number(gap.value) * 0.25).toFixed(2) + ' °C', 'saved gap in degrees');
    for (const [value, text] of [['33', '= 8.25 °C'], ['', ''], ['4', '= 1.00 °C'], ['32', '= 8.00 °C'], [original.detect_gap, null]]) {
      gap.value = value;
      gap.dispatchEvent(new Event('input', {bubbles: true}));
      assert(text === null || degrees.textContent === text, 'gap in degrees for ' + value);
    }
    assert([...field('detect_allow').options].map(o => o.value).join(',') === 'fixed,capped,root,fixed_root,proportional', 'stray pixel allowance choices');
    switchTo('survey');
    assert([...field('survey_lens').options].map(o => o.value).join(',') === 'thermal,wide', 'survey camera choices');
    assert([...field('survey_photo').options].map(o => o.value).join(',') === 'same,wide', 'survey still choices');
    const pattern = field('survey_pattern');
    assert(pattern.value === 'both', 'default survey pattern');
    assert([...pattern.options].map(o => o.value).join(',') === 'both,left_right,fore_aft,fore_only,fore_wide,port,starboard,aft_only','survey pattern choices');
    for (const value of ['left_right','fore_aft','fore_only','fore_wide','port','starboard','aft_only','both']) {
      pattern.value = value;
      pattern.dispatchEvent(new Event('change', {bubbles: true}));
      assert(document.getElementById('survey-pattern-grid').hidden === (value !== 'both'), 'pattern grid visibility');
      assert(document.getElementById('survey-pattern-description').textContent.length > 10, 'pattern description');
    }
    const uploadButton = document.getElementById('terrain-upload');
    assert(uploadButton && uploadButton.type === 'button', 'terrain upload is independent of parameter save');
    uploadButton.click();
    assert(document.getElementById('terrain-upload-status').textContent.includes('Choose'), 'missing terrain file prompt');
    const transfer = new DataTransfer();
    const terrainFile = new File(['test ZIP'], 'terrain.zip');
    transfer.items.add(terrainFile);
    document.getElementById('terrain-file').files = transfer.files;
    const originalXHR = window.XMLHttpRequest;
    let sent;
    window.XMLHttpRequest = class {
      constructor() { this.upload = {}; this.headers = {}; }
      open(method, path) { assert(method === 'POST' && path === '/survey/terrain', 'terrain upload route'); }
      setRequestHeader(name, value) { this.headers[name] = value; }
      send(body) {
        sent = body;
        assert(this.headers['X-CSRF-Token'] === form.elements.namedItem('csrf').value, 'terrain CSRF token');
        this.responseText = 'Terrain installed'; this.onload(); this.onloadend();
      }
    };
    uploadButton.click();
    window.XMLHttpRequest = originalXHR;
    assert(sent instanceof File && sent.name === 'terrain.zip', 'terrain file must be sent directly');
    assert(!uploadButton.disabled && document.getElementById('terrain-upload-status').textContent === 'Terrain installed', 'terrain completion');
    switchTo('system');
    field('brightness').value = '63';
    for (const name of ['network', 'video', 'supportproxy', 'system']) switchTo(name);
    assert(field('brightness').value === '63', 'tab change discarded edits');
    assert(new FormData(form).get('brightness') === '63', 'hidden fields omitted from save');
    field('brightness').value = original.brightness;
    active().dispatchEvent(new KeyboardEvent('keydown', {key: 'ArrowRight', bubbles: true}));
    assert(active().id === 'tab-network' && document.activeElement === active(), 'arrow navigation');
    active().dispatchEvent(new KeyboardEvent('keydown', {key: 'End', bubbles: true}));
    assert(active().id === 'tab-detection', 'End navigation');
    active().dispatchEvent(new KeyboardEvent('keydown', {key: 'Home', bubbles: true}));
    assert(active().id === 'tab-system', 'Home navigation');
    let blocked;
    // Observe whether the application blocked submission, then prevent actual
    // navigation for valid cases too so this test never writes configuration.
    form.addEventListener('submit', event => {
      blocked = event.defaultPrevented;
      event.preventDefault();
    });
    function submit() {
      blocked = undefined;
      form.requestSubmit(form.querySelector('button[value=save]'));
      assert(blocked !== undefined, 'submit handler did not run');
    }
    function reset() {
      for (const [name, value] of Object.entries(original)) field(name).value = value;
      form.dispatchEvent(new Event('input', {bubbles: true}));
    }
    function rejected(changes, badName) {
      reset();
      for (const [name, value] of Object.entries(changes)) field(name).value = value;
      const before = JSON.stringify([...new FormData(form)]);
      submit();
      assert(blocked, 'invalid form submitted: ' + badName);
      assert(!field(badName).closest('.parameter-panel').hidden, 'invalid tab still hidden');
      assert(active().classList.contains('has-error'), 'invalid tab not marked');
      assert(document.activeElement === field(badName), 'wrong focused field: ' + badName);
      assert(field(badName).getAttribute('aria-invalid') === 'true', 'missing highlight: ' + badName);
      const error = document.getElementById(badName + '-error');
      assert(!error.hidden && error.textContent, 'missing inline error: ' + badName);
      assert(JSON.stringify([...new FormData(form)]) === before, 'entered values lost');
    }
    submit();
    assert(blocked === false, 'valid configuration rejected');
    assert(field('network_vpn_enabled').value === 'false', 'VPN defaults off');
    rejected({network_vpn_enabled: 'true', network_vpn_network_id: ''}, 'network_vpn_network_id');
    rejected({network_vpn_network_id: 'abfd31bd474e3f2z'}, 'network_vpn_network_id');
    rejected({network_vpn_network_id: '0000000000000000'}, 'network_vpn_network_id');
    reset();
    field('network_vpn_enabled').value = 'true';
    field('network_vpn_network_id').value = '0123456789abcdef';
    submit(); assert(blocked === false, 'valid VPN network rejected');
    reset();
    rejected({network_secondary_address: '192.168.2.97'}, 'network_secondary_address');
    assert(document.getElementById('network_secondary_address-error').textContent.includes('/24'), 'missing prefix guidance');
    field('network_secondary_address').value = '192.168.2.97/24';
    field('network_secondary_address').dispatchEvent(new Event('input', {bubbles: true}));
    assert(field('network_secondary_address').getAttribute('aria-invalid') === 'false', 'correction still highlighted');
    submit();
    assert(blocked === false, 'corrected prefix rejected');
    rejected({network_secondary_address: '192.168.2.999/24'}, 'network_secondary_address');
    rejected({network_secondary_address: '192.168.2.97/33'}, 'network_secondary_address');
    rejected({network_gateway: '192.168.2.999'}, 'network_gateway');
    rejected({network_primary_address: '192.0.2.25'}, 'network_primary_address');
    rejected({network_primary_address: '192.0.2.0/24'}, 'network_primary_address');
    rejected({network_primary_address: '192.0.2.255/24'}, 'network_primary_address');
    rejected({network_primary_address: '127.0.0.1/8'}, 'network_primary_address');
    rejected({network_primary_address: original.network_secondary_address}, 'network_secondary_address');
    rejected({network_primary_address: '198.51.100.27/24', network_gateway: '203.0.113.1'}, 'network_gateway');
    reset();
    field('network_primary_address').value = '198.51.100.27/24';
    field('proxy_enabled').value = 'false';
    submit();
    assert(blocked === false, 'network configuration requires SupportProxy');
    assert(!document.getElementById('network-reconnect').hidden, 'reconnect instructions missing');
    assert(document.getElementById('network-link').href.includes('198.51.100.27'), 'reconnect link has wrong address');
    rejected({proxy_host: ''}, 'proxy_host');
    rejected({proxy_host: 'rtsp://localhost'}, 'proxy_host');
    rejected({proxy_signing_passphrase: ''}, 'proxy_signing_passphrase');
    rejected({proxy_video2_port: original.proxy_video1_port}, 'proxy_video2_port');
    rejected({proxy_video1_name: ''}, 'proxy_video1_name');
    rejected({main_alias: 'live/main'}, 'main_alias');
    rejected({sub_alias: 'sub 264'}, 'sub_alias');
    rejected({proxy_publish_password: 'bad"password'}, 'proxy_publish_password');
    rejected({mavlink_system_id: '256'}, 'mavlink_system_id');
    rejected({mavlink_system_id: '1.5'}, 'mavlink_system_id');
    rejected({brightness: '101'}, 'brightness');
    rejected({survey_overlap: '91'}, 'survey_overlap');
    rejected({survey_burst: '0'}, 'survey_burst');
    reset();
    field('proxy_enabled').value = 'false';
    field('proxy_host').value = '';
    field('proxy_signing_passphrase').value = '';
    field('network_secondary_address').value = '';
    field('network_gateway').value = '';
    submit();
    assert(blocked === false, 'disabled proxy requires optional fields');
    field('network_primary_address').value = '198.51.100.27/24';
    let restartRequest;
    window.fetch = (url, options) => {
      restartRequest = {url, options};
      return new Promise(() => {}); // Keep the request pending, without any network access.
    };
    form.requestSubmit(form.querySelector('button[value=save_restart]'));
    assert(blocked === true && restartRequest, 'restart navigated away from reconnect instructions');
    assert(restartRequest.url === '/parameters', 'restart posted to wrong endpoint: ' + restartRequest.url);
    assert(restartRequest.options.method === 'POST', 'restart used wrong HTTP method');
    assert(!field('network_primary_address').hasAttribute('placeholder'), 'primary example looks like a configured value');
    assert(!field('network_secondary_address').hasAttribute('placeholder'), 'secondary example looks like a configured value');
    assert(restartRequest.options.body.get('action') === 'save_restart', 'restart action missing');
    assert(restartRequest.options.body.get('network_primary_address') === '198.51.100.27/24', 'new address missing');
    assert(!document.getElementById('network-reconnect').hidden, 'reconnect link lost during request');
    result.textContent = 'PASS parameter tabs, keyboard navigation, cross-tab validation and input preservation';
  } catch (error) {
    result.textContent = 'FAIL ' + error.stack;
  }
})();
"""


def check_parameters_browser(page, script):
    browser = shutil.which('google-chrome') or shutil.which('chromium')
    if browser is None:
        print('SKIP parameter browser checks: Chrome/Chromium not installed')
        return
    # Chrome helpers can briefly retain profile files after --dump-dom exits.
    with tempfile.TemporaryDirectory(prefix='camera-parameters-browser-', ignore_cleanup_errors=True) as temp:
        root = Path(temp)
        # Use the actual server-rendered form and translated validation script,
        # but remove unrelated network scripts and never submit to the camera.
        document = re.sub(r'<script\b[^>]*>.*?</script>', '', page.decode(), flags=re.S)
        example = (Path(__file__).resolve().parents[2] / 'docs/mt11-mount-minus5.json').read_text()
        checks = CHECKS.replace('MOUNT_EXAMPLE', example)
        document = document.replace('</body>', '<script>' + script.decode() +
                                    '</script><script>' + checks + '</script></body>')
        fixture = root / 'form.html'
        fixture.write_text(document)
        run = subprocess.run([browser, '--headless', '--no-sandbox', '--disable-gpu',
                              '--disable-dev-shm-usage', '--no-first-run',
                              '--disable-background-networking', '--disable-component-update',
                              '--disable-extensions', '--virtual-time-budget=3000', '--timeout=10000',
                              '--user-data-dir=' + str(root / 'profile'),
                              '--dump-dom', fixture.as_uri()],
                             capture_output=True, timeout=30)
        match = re.search(r'<pre id="browser-test-result">(.*?)</pre>',
                          run.stdout.decode(), re.S)
        assert run.returncode == 0 and match, run.stderr.decode()[-2000:]
        result = html.unescape(match.group(1))
        assert result.startswith('PASS '), result
        print(result)
