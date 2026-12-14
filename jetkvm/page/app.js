// The JetKVM Mini web page: QEMU (WebAssembly) running the official
// firmware, with the device's web UI, its built-in display and buttons, and
// the QEMU output. The page is the device's surroundings: its network
// (netstack.js), the browser that opens its UI (sw.js, webrtc.js), and the
// phone that sets up its Wi-Fi (phone.js).

const $ = (s) => document.querySelector(s);
const params = new URLSearchParams(location.search);
const board = params.get('board') === 'wifi' ? 'wifi' : 'ethernet';
const T0 = performance.now();

// --- the QEMU output pane ------------------------------------------------
const out = { el: null, lines: [], partial: '', max: 3000 };
function logLine(text, cls = '') {
  const el = out.el;
  if (!el) return;
  const atEnd = el.scrollTop + el.clientHeight >= el.scrollHeight - 30;
  const d = document.createElement('div');
  if (cls) d.className = cls;
  d.textContent = text;
  el.appendChild(d);
  while (el.childElementCount > out.max) el.firstChild.remove();
  if (atEnd) el.scrollTop = el.scrollHeight;
}
const ansi = /\x1b\[[0-9;?]*[A-Za-z]/g;
let lastSerial = performance.now();
let inBootloader = true;               // the ROM and the 2nd stage bootloader run
function serialText(s) {
  lastSerial = performance.now();
  out.partial += s.replace(ansi, '').replace(/\r/g, '');
  let i;
  while ((i = out.partial.indexOf('\n')) >= 0) {
    const line = out.partial.slice(0, i);
    out.partial = out.partial.slice(i + 1);
    if (line.startsWith('ESP-ROM:')) inBootloader = true;
    else if (/^I \(\d+\) cpu_start: /.test(line)) inBootloader = false;
    logLine(line, /^E \(/.test(line) ? 'err' : /^W \(/.test(line) ? 'warn' : '');
  }
}
function note(s) { logLine(s, 'note'); }
function status(s) { $('#status').textContent = s; }

// --- front panel (the st7789 chardev protocol: hw/display/st7789.c) ---------
class Panel {
  constructor(port) {
    this.port = port; this.buf = new Uint8Array(0);
    this.canvas = $('#panel'); this.ctx = this.canvas.getContext('2d');
    for (const b of document.querySelectorAll('.btn[data-n]')) {
      const n = b.dataset.n;
      const press = (e) => { e.preventDefault(); b.classList.add('down'); this.send(`press ${n}\n`); };
      const release = () => { if (b.classList.contains('down')) { b.classList.remove('down'); this.send(`release ${n}\n`); } };
      b.addEventListener('pointerdown', press);
      b.addEventListener('pointerup', release);
      b.addEventListener('pointerleave', release);
    }
  }
  send(s) { this.port.write(new TextEncoder().encode(s)); }
  poll() {
    const d = this.port.read();
    if (!d) return;
    const b = new Uint8Array(this.buf.length + d.length);
    b.set(this.buf); b.set(d, this.buf.length);
    let o = 0, last = null;
    while (b.length - o >= 5 && b[o] === 70) {               // 'F' w h rgb
      const w = b[o + 1] | b[o + 2] << 8, h = b[o + 3] | b[o + 4] << 8;
      const need = 5 + w * h * 3;
      if (b.length - o < need) break;
      last = [w, h, b.subarray(o + 5, o + need)];
      o += need;
    }
    if (o < b.length && b[o] !== 70) o = b.length;          // out of sync
    this.buf = b.slice(o);
    if (last) this.draw(...last);
  }
  draw(w, h, rgb) {
    if (this.canvas.width !== w) { this.canvas.width = w; this.canvas.height = h; }
    const img = this.ctx.createImageData(w, h);
    for (let i = 0, j = 0; i < w * h * 3; i += 3, j += 4) {
      img.data[j] = rgb[i]; img.data[j + 1] = rgb[i + 1]; img.data[j + 2] = rgb[i + 2]; img.data[j + 3] = 255;
    }
    this.ctx.putImageData(img, 0, 0);
  }
}

// --- the device's web UI (fetches routed here by sw.js) -----------------------
const JetKVM = window.JetKVM = {
  net: null,
  ready: false,
  // called by the shim the service worker puts in the UI's HTML
  installShim(win) {
    const page = this;
    win.jetkvmShim = true;              // a document of the device (see watchFrame)
    // where the UI navigates to, for watchFrame
    win.navigation?.addEventListener('navigate', (e) => { page.lastNav = e.destination.url; });
    // the frame was opened at <page>/dev/...: show the UI its own path
    const dev = new URL('dev/', location.href).pathname;
    if (win.location.pathname.startsWith(dev))
      win.history.replaceState(win.history.state, '', '/' + win.location.pathname.slice(dev.length) + win.location.search);
    const WS = function (url, protocols) {
      const u = new URL(url, win.location.href);
      const ws = new TcpWebSocket(page.net, u.pathname + u.search,
                                  protocols ? [].concat(protocols) : []);
      if (params.has('debug')) {
        note('WebSocket ' + u.pathname);
        ws.addEventListener('message', (e) => note('ws <- ' + String(e.data).slice(0, 300)));
        const send = ws.send.bind(ws); ws.send = (d) => { note('ws -> ' + String(d).slice(0, 300)); send(d); };
        ws.addEventListener('close', (e) => note('ws closed ' + e.code));
      }
      return ws;
    };
    Object.assign(WS, { CONNECTING: 0, OPEN: 1, CLOSING: 2, CLOSED: 3 });
    WS.prototype = TcpWebSocket.prototype;      // for "instanceof WebSocket" checks
    win.WebSocket = WS;
    if (typeof installRtcShim === 'function') installRtcShim(win, page);
  },
};

async function deviceFetch(msg, port) {
  if (!JetKVM.net || !JetKVM.ready) {
    port.postMessage({ status: 503, statusText: 'device not on the network yet', headers: [['Content-Type', 'text/html']],
      body: new TextEncoder().encode('<meta http-equiv="refresh" content="3"><body style="font:15px system-ui;padding:2em;color:#555">The emulated JetKVM Mini is starting; this page reloads by itself...</body>') });
    return;
  }
  // the device only answers to its own address (else 421)
  const headers = msg.headers.map(([k, v]) => {
    if (/^(origin|referer)$/i.test(k)) {
      try { const u = new URL(v); if (u.origin === location.origin) v = `http://${GUEST_IP}` + (k.toLowerCase() === 'origin' ? '' : u.pathname.replace(/^.*\/dev\//, '/') + u.search); } catch { /* keep */ }
    }
    return [k, v];
  });
  try {
    const r = await httpRequest(JetKVM.net, { method: msg.method, path: msg.path, headers, body: msg.body });
    // the device serves its UI files gzip-compressed; a response made by the
    // service worker is not decoded by the browser, so do it here
    const ce = r.headers.find(([k]) => /^content-encoding$/i.test(k))?.[1];
    if (ce && /gzip|deflate/i.test(ce) && r.body.length) {
      r.body = new Uint8Array(await new Response(new Blob([r.body]).stream()
        .pipeThrough(new DecompressionStream(/gzip/i.test(ce) ? 'gzip' : 'deflate'))).arrayBuffer());
      r.headers = r.headers.filter(([k]) => !/^content-encoding$/i.test(k));
    }
    if (params.has('debug')) note(`${msg.method} ${msg.path} -> ${r.status} (${r.body.length} bytes)`);
    port.postMessage(r, [r.body.buffer]);
  } catch (e) {
    note(`${msg.method} ${msg.path} failed: ${e.message}`);
    port.postMessage({ status: 502, statusText: String(e.message || e), headers: [], body: null });
  }
}

// --- QEMU ------------------------------------------------------------------
async function loadPack(name) {
  const r = await fetch(name);
  if (!r.ok) throw new Error(`${name}: HTTP ${r.status}`);
  const total = +r.headers.get('content-length') || 0;
  let got = 0;
  const counter = new TransformStream({ transform(chunk, c) {
    got += chunk.length;
    if (total) status(`loading the chip ROM ${Math.round(got / total * 100)}%`);
    c.enqueue(chunk);
  } });
  const buf = new Uint8Array(await new Response(r.body.pipeThrough(counter)
    .pipeThrough(new DecompressionStream('gzip'))).arrayBuffer());
  const hlen = buf[0] | buf[1] << 8 | buf[2] << 16 | buf[3] << 24;
  const index = JSON.parse(new TextDecoder().decode(buf.subarray(4, 4 + hlen)));
  return index.files.map((f) => [f.name, buf.subarray(4 + hlen + f.offset, 4 + hlen + f.offset + f.size)]);
}

// before anything else: the board to emulate, unless the URL says it
function chooseBoard() {
  document.body.classList.add('choosing');
  status('choose a board');
  $('#fw-label').textContent = params.get('fw') || 'latest';
  for (const c of document.querySelectorAll('#start [data-board]')) c.onclick = () => {
    const p = new URLSearchParams(location.search);
    p.set('board', c.dataset.board);
    location.search = p.toString();
  };
  $('#start-fw').onclick = $('#fw-btn').onclick;
}

async function start() {
  out.el = $('#out');
  $('#fw-btn').onclick = () => openFirmwarePage({ board: params.get('board'), fw: params.get('fw') || 'latest' });
  if (!params.has('board')) return chooseBoard();
  document.body.dataset.board = board;
  placeDevice();
  $('#board').textContent = board === 'wifi' ? 'JetKVM Mini W (Wi-Fi)' : 'JetKVM Mini (Ethernet)';
  if (!window.crossOriginIsolated) {
    if (!navigator.serviceWorker) return status('this page needs a secure context (http://localhost or https)');
    if (!sessionStorage.coiReload) {
      sessionStorage.coiReload = 1;
      await navigator.serviceWorker.register('sw.js');
      await navigator.serviceWorker.ready;
      return location.reload();
    }
    return status('no cross-origin isolation (SharedArrayBuffer): use a recent Chrome, Edge or Firefox');
  }
  delete sessionStorage.coiReload;
  await navigator.serviceWorker.register('sw.js');
  await navigator.serviceWorker.ready;
  navigator.serviceWorker.addEventListener('message', (e) => {
    if (e.data?.type === 'jetkvm-fetch') deviceFetch(e.data, e.ports[0]);
  });
  if (!navigator.serviceWorker.controller) return location.reload();

  const fw = await loadFirmware(params.get('fw') || 'latest', board, status);
  $('#fw-label').textContent = fw.label;
  note(`firmware: ${fw.label} (${board === 'wifi' ? 'wireless' : 'ethernet'})`);
  status('loading the chip ROM...');
  const files = [['/flash.bin', fw.data], ...await loadPack('esp32p4-rom.pack.gz')];
  status('loading QEMU...');
  const { default: createQemu } = await import('./qemu-system-riscv32.js');
  const args = ['-L', '/share', '-machine', `esp32p4,board=${board}`,
    '-drive', 'file=/flash.bin,if=mtd,format=raw',
    '-chardev', 'wasm,id=serial', '-serial', 'chardev:serial', '-monitor', 'none',
    '-chardev', 'wasm,id=panel', '-global', 'st7789.chardev=panel',
    '-nic', 'wasm,port=eth',
    '-global', `tc358743.fps=${params.get('fps') || 30}`];
  // The test sound costs the emulated device 8000 USB packets a second: too
  // much for a phone, where it keeps the firmware from booting. Off there
  // unless ?beep=1; ?beep=0 turns it off anywhere.
  const mobile = navigator.userAgentData?.mobile ?? /Android|iPhone|iPad|iPod|Mobi/i.test(navigator.userAgent);
  if (params.get('beep') === '0' || (mobile && params.get('beep') !== '1'))
    args.push('-global', 'driver=esp32p4.usb_otg,property=beep,value=off');
  if (board === 'wifi') args.push('-chardev', 'wasm,id=air', '-global', 'driver=esp32c5.hosted,property=ble-chardev,value=air');
  note('qemu-system-riscv32 ' + args.join(' '));
  const M = await createQemu({
    arguments: args,
    preRun: [(m) => {
      m.FS.mkdir('/share');
      for (const [name, data] of files) m.FS.writeFile(name, data);
    }],
    print: (s) => logLine(s),
    printErr: (s) => { if (!/unsupported syscall/.test(s)) logLine(s, 'qemu'); },
  });
  status('booting');
  const ports = new WasmPorts(M);
  let panel = null, serial = null, eth = null, phone = null;
  const serialDec = new TextDecoder();   // one decoder: characters split between reads
  const tick = () => {
    const p = ports.refresh();
    if (!serial && p.get('serial')) serial = p.get('serial');
    if (!panel && p.get('panel')) panel = new Panel(p.get('panel'));
    if (!eth && p.get('eth')) {
      eth = p.get('eth');
      JetKVM.net = new NetStack((f) => eth.write(f), note);
      JetKVM.net.onLease = () => waitForDevice();
      JetKVM.net.onRestart = () => {
        waitGen++;
        JetKVM.ready = false;
        document.body.classList.remove('ready');
        document.body.classList.add('restarting');
        status('device restarting...');
        $('#ui').src = 'about:blank';
        placeDevice();
      };
    }
    if (!phone && board === 'wifi' && p.get('air') && typeof Phone === 'function') phone = new Phone(p.get('air'), $('#phone'));
    if (serial) { const b = serial.read(); if (b) serialText(serialDec.decode(b, { stream: true })); }
    panel?.poll();
    if (eth) for (const f of eth.read()) JetKVM.net.input(f);
    phone?.poll();
  };
  setInterval(tick, 4);
  // Rarely (a few boots in a hundred, in the browser only, not understood
  // yet) the bootloader stops while it checks the app image, with no more
  // output: a bootloader silent for 30 s means that, so start again. Only
  // the bootloader is watched: the app can stay silent longer on a slow
  // device (on a phone, its first NVS setup takes more than 15 s), and it
  // has its own watchdogs. Only the time this page runs on schedule counts:
  // when the browser starves it (a slow phone), nobody drains the serial
  // port and the emulated chip waits on it, silent but not stuck.
  lastSerial = performance.now();
  let lastTick = performance.now(), silent = 0;
  const watchdog = setInterval(() => {
    if (JetKVM.net?.leased) { clearInterval(watchdog); delete sessionStorage.bootRetries; return; }
    const now = performance.now(), dt = now - lastTick;
    lastTick = now;
    silent = !inBootloader || now - lastSerial < dt ? 0 : silent + (dt < 2000 ? dt : 0);
    if (silent < 30000) return;
    clearInterval(watchdog);
    const n = +(sessionStorage.bootRetries || 0);
    if (n >= 2) { status('error: the emulated device stopped while booting (reload to try again)'); return; }
    sessionStorage.bootRetries = n + 1;
    logLine('the emulated device stopped while booting: restarting it', 'warn');
    setTimeout(() => location.reload(), 1500);
  }, 1000);
  $('#serial-in').addEventListener('keydown', (e) => {
    if (e.key === 'Enter' && serial) { serial.write(new TextEncoder().encode(e.target.value + '\r')); e.target.value = ''; }
  });
}

// Wi-Fi board: the device's screen sits next to the phone until the device is
// on the network, then goes back to the right column
function placeDevice() {
  const inMain = document.body.dataset.board === 'wifi' && !document.body.classList.contains('ready') &&
                 !document.body.classList.contains('restarting');
  const dev = $('#device'), dest = inMain ? $('#wait-row') : $('#right');
  if (dev.parentElement === dest) return;
  if (inMain) dest.append(dev); else dest.prepend(dev);
}

let waitGen = 0;
async function waitForDevice() {
  const gen = ++waitGen;                // a restart starts a new wait
  status('on the network, waiting for the web server...');
  for (;;) {
    try {
      const r = await httpRequest(JetKVM.net, { path: '/device/status' });
      if (gen !== waitGen) return;
      if (r.status === 200) break;
    } catch { /* not yet */ }
    await new Promise((r) => setTimeout(r, 2000));
    if (gen !== waitGen) return;
  }
  JetKVM.ready = true;
  status(`ready (${((performance.now() - T0) / 1000).toFixed(0)} s)`);
  note('device web UI is up at 10.0.2.15');
  $('#ui').src = 'dev/';
  document.body.classList.remove('restarting');
  document.body.classList.add('ready');
  placeDevice();
}

// The UI believes it is at the root of its own site. Its in-page navigation
// stays in the frame, but a full one (location.assign('/login-local'), a
// reload) of a path outside this page's folder leaves the service worker's
// scope when the page is not served from the site root: the web server
// answers instead of the device. Bring such a frame back under dev/.
function watchFrame() {
  const ui = $('#ui');
  ui.addEventListener('load', () => {
    if (!JetKVM.ready) return;
    const dev = new URL('dev/', location.href);
    let target = null;
    try {
      const w = ui.contentWindow;
      if (w.location.href === 'about:blank' || w.jetkvmShim) return;
      target = new URL(w.location.href);   // the web server's page (a 404)
    } catch {
      // the web server's answer was blocked (no isolation headers): it is
      // where the UI last navigated to, or else the UI's start
      try { target = new URL(JetKVM.lastNav); } catch { target = new URL('/', location.href); }
    }
    if (target.origin !== location.origin || target.pathname.startsWith(dev.pathname)) target = new URL('/', location.href);
    JetKVM.lastNav = null;
    ui.src = new URL(target.pathname.replace(/^\//, '') + target.search, dev).href;
  });
}
watchFrame();

start().catch((e) => {
  status('error: ' + e.message); note(String(e.stack || e));
  if (/firmware|GitHub|HTTP|fetch/i.test(e.message)) logLine('choose another firmware, or your own, with the Firmware button (top right)', 'warn');
});
