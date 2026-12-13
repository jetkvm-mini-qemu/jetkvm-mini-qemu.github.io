// A phone running the JetKVM Wi-Fi setup over the ESP32-C5 model's BLE "air"
// (QEMU "ble-chardev", here a wasm port): the JavaScript version of
// qemu/net/ble_phone.py and of the phone panel of qemu/net/panel-server.py.
//
// Air protocol, text lines:
//   from QEMU  adv <adv hex|-> <scan response hex|-> / advstop /
//              connected / disconnected <reason> / l2cap <cid> <hex> / error <text>
//   to QEMU    connect / disconnect / l2cap <cid> <hex> / state
// On top: an ATT/GATT client, ESP-IDF protocomm Security 1 (X25519, the code
// hashed into the key, AES-256-CTR) and the network_provisioning messages.

const hex = (b) => Array.from(b, (x) => x.toString(16).padStart(2, '0')).join('');
const unhex = (s) => new Uint8Array((s.match(/../g) || []).map((x) => parseInt(x, 16)));
const cat = (...a) => { const r = new Uint8Array(a.reduce((n, x) => n + x.length, 0)); let o = 0; for (const x of a) { r.set(x, o); o += x.length; } return r; };
const le16 = (v) => new Uint8Array([v & 255, v >> 8 & 255]);
const rd16 = (b, o) => b[o] | b[o + 1] << 8;
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
class PhoneError extends Error {}

// --- X25519 (RFC 7748) ---
const P25519 = (1n << 255n) - 19n;
function modp(a) { a %= P25519; return a < 0n ? a + P25519 : a; }
function powp(b, e) { let r = 1n; b = modp(b); while (e > 0n) { if (e & 1n) r = r * b % P25519; b = b * b % P25519; e >>= 1n; } return r; }
function toBig(b) { let x = 0n; for (let i = b.length - 1; i >= 0; i--) x = x << 8n | BigInt(b[i]); return x; }
function fromBig(x) { const b = new Uint8Array(32); for (let i = 0; i < 32; i++) { b[i] = Number(x & 255n); x >>= 8n; } return b; }
function x25519(k, u) {
  k = k.slice(); k[0] &= 248; k[31] &= 127; k[31] |= 64;
  const kk = toBig(k), x1 = toBig(u) & ((1n << 255n) - 1n);
  let x2 = 1n, z2 = 0n, x3 = x1, z3 = 1n, swap = 0n;
  for (let t = 254n; t >= 0n; t--) {
    const kt = kk >> t & 1n;
    swap ^= kt;
    if (swap) { [x2, x3] = [x3, x2]; [z2, z3] = [z3, z2]; }
    swap = kt;
    const a = modp(x2 + z2), b = modp(x2 - z2), aa = a * a % P25519, bb = b * b % P25519, e = modp(aa - bb);
    const c = modp(x3 + z3), d = modp(x3 - z3), da = d * a % P25519, cb = c * b % P25519;
    x3 = modp((da + cb) ** 2n); z3 = modp(x1 * modp(da - cb) ** 2n);
    x2 = aa * bb % P25519; z2 = modp(e * (aa + 121665n * e));
  }
  if (swap) { x2 = x3; z2 = z3; }
  return fromBig(x2 * powp(z2, P25519 - 2n) % P25519);
}

// --- AES-256-CTR keeping its stream position (mbedtls nc_off) ---
class AesCtr {
  constructor(key, nonce) { this.keyP = crypto.subtle.importKey('raw', key, 'AES-CTR', false, ['encrypt']); this.nonce = toBigBE(nonce); this.off = 0; }
  async crypt(data) {
    const blk = Math.floor(this.off / 16), skip = this.off % 16;
    const ctr = (this.nonce + BigInt(blk)) % (1n << 128n);
    const counter = new Uint8Array(16); let c = ctr;
    for (let i = 15; i >= 0; i--) { counter[i] = Number(c & 255n); c >>= 8n; }
    const ks = new Uint8Array(await crypto.subtle.encrypt({ name: 'AES-CTR', counter, length: 128 },
                                                          await this.keyP, new Uint8Array(skip + data.length)));
    this.off += data.length;
    return data.map((x, i) => x ^ ks[skip + i]);
  }
}
function toBigBE(b) { let x = 0n; for (const v of b) x = x << 8n | BigInt(v); return x; }

// --- protobuf ---
function varint(v) { v = BigInt.asUintN(64, BigInt(v)); const o = []; do { let b = Number(v & 127n); v >>= 7n; if (v) b |= 128; o.push(b); } while (v); return new Uint8Array(o); }
function pb(...fields) {
  const parts = [];
  for (const [num, val] of fields) {
    if (val === null || val === undefined) continue;
    if (typeof val === 'number' || typeof val === 'boolean') parts.push(varint(num << 3), varint(Number(val)));
    else { const v = typeof val === 'string' ? new TextEncoder().encode(val) : val; parts.push(varint(num << 3 | 2), varint(v.length), v); }
  }
  return cat(...parts);
}
function pbParse(d) {
  const out = {}; let i = 0;
  const rv = () => { let v = 0n, s = 0n; for (;;) { const b = d[i++]; v |= BigInt(b & 127) << s; s += 7n; if (!(b & 128)) return v; } };
  while (i < d.length) {
    const key = Number(rv()), num = key >> 3, wt = key & 7; let v;
    if (wt === 0) v = Number(BigInt.asIntN(64, rv()));
    else if (wt === 2) { const n = Number(rv()); v = d.slice(i, i + n); i += n; }
    else if (wt === 5) { v = d[i] | d[i + 1] << 8 | d[i + 2] << 16 | d[i + 3] << 24; i += 4; }
    else if (wt === 1) { v = 0; i += 8; }
    else throw new PhoneError('bad protobuf wire type ' + wt);
    (out[num] ||= []).push(v);
  }
  return out;
}
const pbGet = (m, n, def) => (m[n] ? m[n][0] : def);
const EMPTY = new Uint8Array(0);
const AUTH = ['open', 'WEP', 'WPA', 'WPA2', 'WPA/WPA2', 'WPA2-Enterprise', 'WPA3', 'WPA2/WPA3'];
const STA = ['connected', 'connecting', 'disconnected', 'failed'];

function parseAd(d) {
  const out = { name: null }; let i = 0;
  while (i < d.length) {
    const n = d[i]; if (!n || i + 1 + n > d.length) break;
    const t = d[i + 1], v = d.subarray(i + 2, i + 1 + n);
    if (t === 8 || t === 9) out.name = new TextDecoder().decode(v);
    i += 1 + n;
  }
  return out;
}

class BlePhone {
  constructor(port, log) {
    this.port = port; this.log = log;
    this.buf = ''; this.adv = null; this.connected = false; this.mtu = 23; this.MTU = 512;
    this.endpoints = {}; this.crypto = null; this.attWait = null; this.evWait = null;
    this.onChange = () => {};
    this.send('state');
  }
  send(line) { this.port.write(new TextEncoder().encode(line + '\n')); }
  poll() {
    const d = this.port.read();
    if (!d) return;
    this.buf += new TextDecoder().decode(d);
    let i;
    while ((i = this.buf.indexOf('\n')) >= 0) { const l = this.buf.slice(0, i).trim(); this.buf = this.buf.slice(i + 1); if (l) this.line(l); }
  }
  lost(why) {
    const was = this.connected;
    this.connected = false; this.crypto = null;
    if (was) { this.attWait?.(null); this.log('Bluetooth: disconnected (' + why + ')'); }
    this.onChange();
  }
  line(l) {
    const w = l.split(/\s+/);
    if (w[0] === 'adv') { this.adv = [w[1] && w[1] !== '-' ? unhex(w[1]) : EMPTY, w[2] && w[2] !== '-' ? unhex(w[2]) : EMPTY]; this.onChange(); }
    else if (w[0] === 'advstop') { this.adv = null; this.onChange(); }
    else if (w[0] === 'connected') { this.connected = true; this.evWait?.('connected'); this.onChange(); }
    else if (w[0] === 'disconnected') {
      const r = parseInt(w[1] || '0');
      this.lost({ 0x13: 'by the phone', 0x16: 'by the device', 0x08: 'link lost' }[r] || 'reason 0x' + r.toString(16));
    } else if (w[0] === 'error') this.evWait?.('error ' + w.slice(1).join(' '));
    else if (w[0] === 'l2cap' && w.length >= 2) this.l2cap(parseInt(w[1]), w[2] ? unhex(w[2]) : EMPTY);
  }
  l2capSend(cid, data) { this.send(`l2cap ${cid} ${hex(data)}`); }
  l2cap(cid, d) {
    if (cid === 4) {
      const op = d[0] || 0;
      if (op === 0x02) { this.mtu = Math.max(23, Math.min(this.MTU, rd16(d, 1))); this.l2capSend(4, cat([3], le16(this.MTU))); }
      else if (op === 0x1d) this.l2capSend(4, new Uint8Array([0x1e]));
      else if (op === 0x1b) { /* notification */ }
      else if ((op & 1) || op === 0x13 || op === 0x19) this.attWait?.(d);
      else this.l2capSend(4, new Uint8Array([1, op, 0, 0, 6]));
    } else if (cid === 5 && d.length) {
      if (d[0] === 0x12) this.l2capSend(5, new Uint8Array([0x13, d[1], 2, 0, 0, 0]));
      else if (d[0] !== 1 && d[0] !== 0x13) this.l2capSend(5, new Uint8Array([1, d[1], 2, 0, 0, 0]));
    } else if (cid === 6 && d.length && d[0] === 1) this.l2capSend(6, new Uint8Array([5, 5]));
  }
  att(req, expect) {
    return new Promise((resolve, reject) => {
      const t = setTimeout(() => { this.attWait = null; reject(new PhoneError('the device did not answer (ATT timeout)')); }, 15000);
      this.attWait = (rsp) => {
        clearTimeout(t); this.attWait = null;
        if (rsp === null) return reject(new PhoneError('the device disconnected'));
        if (rsp[0] === 1) return resolve([null, rsp[4] || 0]);
        if (rsp[0] !== expect) return reject(new PhoneError('unexpected ATT response 0x' + rsp[0].toString(16)));
        resolve([rsp.subarray(1), 0]);
      };
      this.l2capSend(4, req);
    });
  }
  async read(h) {
    let [data, err] = await this.att(cat([0x0a], le16(h)), 0x0b);
    if (!data) throw new PhoneError(`read of handle ${h} failed (ATT error 0x${err.toString(16)})`);
    let value = data;
    while (data && data.length === this.mtu - 1) {
      [data] = await this.att(cat([0x0c], le16(h), le16(value.length)), 0x0d);
      if (data) value = cat(value, data);
    }
    return value;
  }
  async write(h, v) {
    if (v.length <= this.mtu - 3) {
      const [d, e] = await this.att(cat([0x12], le16(h), v), 0x13);
      if (!d) throw new PhoneError('write failed (ATT error 0x' + e.toString(16) + ')');
      return;
    }
    const chunk = this.mtu - 5;
    for (let off = 0; off < v.length; off += chunk) {
      const [d, e] = await this.att(cat([0x16], le16(h), le16(off), v.subarray(off, off + chunk)), 0x17);
      if (!d) throw new PhoneError('long write failed (ATT error 0x' + e.toString(16) + ')');
    }
    const [d, e] = await this.att(new Uint8Array([0x18, 1]), 0x19);
    if (!d) throw new PhoneError('long write failed (ATT error 0x' + e.toString(16) + ')');
  }
  async discover() {
    const [rsp] = await this.att(cat([2], le16(this.MTU)), 3);
    if (rsp) this.mtu = Math.max(23, Math.min(this.MTU, rd16(rsp, 0)));
    const handles = []; let start = 1;
    while (start <= 0xffff) {
      const [r] = await this.att(cat([4], le16(start), le16(0xffff)), 5);
      if (!r) break;
      const step = r[0] === 1 ? 4 : 18, body = r.subarray(1);
      let last = start;
      for (let i = 0; i + step <= body.length; i += step) { const h = rd16(body, i); handles.push([h, body.slice(i + 2, i + step)]); last = h; }
      if (last === 0xffff || last < start) break;
      start = last + 1;
    }
    this.endpoints = {}; let value = null;
    for (const [h, uuid] of handles) {
      if (uuid.length === 16) value = h;
      else if (uuid[0] === 1 && uuid[1] === 0x29 && value !== null)
        this.endpoints[new TextDecoder().decode(await this.read(h)).replace(/\0+$/, '')] = value;
    }
    if (!this.endpoints['prov-session']) throw new PhoneError('no provisioning service on the device');
    this.log('Bluetooth: GATT endpoints ' + Object.keys(this.endpoints).sort().join(', '));
  }
  async request(ep, data, encrypted = true) {
    const h = this.endpoints[ep];
    if (h === undefined) throw new PhoneError(`no ${ep} endpoint on the device`);
    if (encrypted) { if (!this.crypto) throw new PhoneError('no secure session'); data = await this.crypto.crypt(data); }
    await this.write(h, data);
    const rsp = await this.read(h);
    return encrypted ? this.crypto.crypt(rsp) : rsp;
  }
  deviceName() { if (!this.adv) return null; return parseAd(this.adv[0]).name || parseAd(this.adv[1]).name || '(unnamed)'; }
  async connect() {
    if (this.connected) return;
    if (!this.adv) throw new PhoneError('no device is advertising');
    const ev = await new Promise((res) => { const t = setTimeout(() => res('connection timed out'), 8000); this.evWait = (e) => { clearTimeout(t); this.evWait = null; res(e); }; this.send('connect'); });
    if (ev !== 'connected') throw new PhoneError(ev);
    this.mtu = 23;
    this.log('Bluetooth: connected to ' + this.deviceName());
    try {
      await this.discover();
      const ver = await this.request('proto-ver', new TextEncoder().encode('---'), false);
      this.log('Bluetooth: provisioning ' + new TextDecoder().decode(ver));
    } catch (e) { this.disconnect(); throw e; }
  }
  disconnect() { if (this.connected) this.send('disconnect'); }
  async startSession(pop) {
    if (!this.connected) throw new PhoneError('not connected');
    this.crypto = null;
    const priv = crypto.getRandomValues(new Uint8Array(32));
    const base = new Uint8Array(32); base[0] = 9;
    const pub = x25519(priv, base);
    const r0 = pbParse(await this.request('prov-session', pb([2, 1], [11, pb([1, 0], [20, pb([1, pub])])]), false));
    const sr0 = pbParse(pbGet(pbParse(pbGet(r0, 11, EMPTY)), 21, EMPTY));
    if (pbGet(sr0, 1, 0) !== 0) throw new PhoneError('session refused (status ' + pbGet(sr0, 1) + ')');
    const devPub = pbGet(sr0, 2, EMPTY), devRand = pbGet(sr0, 3, EMPTY);
    if (devPub.length !== 32 || devRand.length !== 16) throw new PhoneError('bad session response');
    const key = x25519(priv, devPub);
    if (pop) {
      const h = new Uint8Array(await crypto.subtle.digest('SHA-256', new TextEncoder().encode(pop)));
      for (let i = 0; i < 32; i++) key[i] ^= h[i];
    }
    const c = new AesCtr(key, devRand);
    const cmd1 = pb([2, 1], [11, pb([1, 2], [22, pb([2, await c.crypt(devPub)])])]);
    let ok = false;
    try {
      const r = pbParse(await this.request('prov-session', cmd1, false));
      const sr1 = pbParse(pbGet(pbParse(pbGet(r, 11, EMPTY)), 23, EMPTY));
      const verify = await c.crypt(pbGet(sr1, 3, EMPTY));
      ok = pbGet(sr1, 1, 0) === 0 && hex(verify) === hex(pub);
    } catch (e) { if (!(e instanceof PhoneError)) throw e; }
    if (!ok) { this.disconnect(); throw new PhoneError('wrong code'); }
    this.crypto = c;
    this.log('Bluetooth: secure session established');
    this.onChange();
  }
  async scan() {
    let r = pbParse(await this.request('prov-scan', pb([1, 0], [10, pb([1, false], [4, 120])])));
    if (pbGet(r, 2, 0)) throw new PhoneError('scan failed (status ' + pbGet(r, 2) + ')');
    let count = 0; const end = Date.now() + 60000;
    while (Date.now() < end) {
      await sleep(500);
      r = pbParse(await this.request('prov-scan', pb([1, 2], [12, EMPTY])));
      const st = pbParse(pbGet(r, 13, EMPTY));
      count = pbGet(st, 2, 0);
      if (pbGet(st, 1, 0)) break;
    }
    const nets = [];
    while (nets.length < count) {
      const n = Math.min(4, count - nets.length);
      r = pbParse(await this.request('prov-scan', pb([1, 4], [14, pb([1, nets.length], [2, n])])));
      const entries = pbParse(pbGet(r, 15, EMPTY))[1] || [];
      if (!entries.length) break;
      for (const e0 of entries) {
        const e = pbParse(e0), a = pbGet(e, 5, 0);
        nets.push({ ssid: new TextDecoder().decode(pbGet(e, 1, EMPTY)), channel: pbGet(e, 2, 0),
                    rssi: pbGet(e, 3, 0) | 0, auth: AUTH[a] || '?' });
      }
    }
    return nets;
  }
  async join(ssid, password) {
    let r = pbParse(await this.request('prov-config', pb([1, 2], [12, pb([1, ssid], [2, password || null])])));
    if (pbGet(pbParse(pbGet(r, 13, EMPTY)), 1, 0)) throw new PhoneError('the device refused the network settings');
    r = pbParse(await this.request('prov-config', pb([1, 4], [14, EMPTY])));
    if (pbGet(pbParse(pbGet(r, 15, EMPTY)), 1, 0)) throw new PhoneError('the device could not apply the settings');
    this.log('Bluetooth: sent network ' + ssid);
  }
  async status() {
    const r = pbParse(await this.request('prov-config', pb([1, 0], [10, EMPTY])));
    const st = pbParse(pbGet(r, 11, EMPTY)), s = pbGet(st, 2, 0);
    const out = { state: STA[s] || String(s) };
    if (st[10]) out.reason = ['wrong password', 'network not found'][Math.min(pbGet(st, 10), 1)];
    if (st[11]) { const c = pbParse(pbGet(st, 11)); out.ip = new TextDecoder().decode(pbGet(c, 1, EMPTY)); out.ssid = new TextDecoder().decode(pbGet(c, 3, EMPTY)); }
    return out;
  }
}

// is the device up on the network (the web server answers)?
async function waitOnNetwork(ms) {
  const end = Date.now() + ms;
  while (Date.now() < end) {
    if (JetKVM.net?.leased) {
      try { if ((await httpRequest(JetKVM.net, { path: '/device/status' })).status === 200) return true; } catch { /* not yet */ }
    }
    await sleep(2000);
  }
  return false;
}

// The emulated Wi-Fi networks (the C5 model's default "networks" property)
const KNOWN_NETWORKS = [
  { ssid: 'QEMU-Home', password: 'jetkvm-home', band: '2.4 GHz' },
  { ssid: 'QEMU-Office', password: 'jetkvm-office', band: '5 GHz' },
  { ssid: 'QEMU-Guest', password: '', band: '2.4 GHz' },
];

// The phone panel (as panel-server.py's)
class Phone {
  constructor(port, el) {
    this.el = el; this.logs = [];
    this.p = new BlePhone(port, (m) => this.log(m));
    this.p.onChange = () => { if (!this.p.connected && (this.step === 'code' || this.step === 'networks')) this.step = 'idle'; this.render(); };
    this.step = 'idle'; this.busy = null; this.error = null; this.networks = []; this.status = null; this.joined = null;
    this.sel = null; this.draft = { code: '', pw: '' };
    this.render();
  }
  poll() { this.p.poll(); }
  log(m) { this.logs = [...this.logs, new Date().toTimeString().slice(0, 8) + ' ' + m].slice(-12); note(m); }
  async run(what, fn) {
    if (this.busy) return;
    this.busy = what; this.error = null; this.render();
    try { await fn(); } catch (e) { this.error = e.message; this.log('error: ' + e.message); }
    this.busy = null; this.render();
  }
  async connect() { await this.p.connect(); this.step = 'code'; this.status = this.joined = null; }
  async code(c) {
    try { await this.p.startSession(c); } catch (e) {
      await sleep(500);
      for (let i = 0; i < 20 && !this.p.adv; i++) await sleep(250);
      try { await this.connect(); } catch { /* next try */ }
      throw e;
    }
    this.step = 'networks';
    await this.scan();
  }
  async scan() {
    this.log('scanning for networks...');
    this.networks = (await this.p.scan()).sort((a, b) => b.rssi - a.rssi);
    this.log(this.networks.length + ' network(s) found');
  }
  async join(ssid, pw) {
    await this.p.join(ssid, pw);
    this.step = 'joining'; this.status = { state: 'connecting' }; this.render();
    const end = Date.now() + 60000;
    while (Date.now() < end && !this.joined) {
      await sleep(1000);
      let st;
      try { st = await this.p.status(); } catch (e) {
        if (this.status.state === 'connected') break;
        // the device restarts to apply the settings, which drops the link
        // before it reports: look for it on the network instead
        if (!(e instanceof PhoneError) || this.p.connected) throw e;
        this.log('the device dropped Bluetooth; waiting for it on the network...');
        this.status = { state: 'restarting' }; this.render();
        if (await waitOnNetwork(90000)) { this.joined = { ssid, ip: GUEST_IP }; this.log(`device joined ${ssid}, address ${GUEST_IP}`); break; }
        throw e;
      }
      this.status = st; this.render();
      if (st.state === 'connected') { this.joined = st; this.log(`device joined ${st.ssid || ssid}, address ${st.ip || '?'}`); }
      else if (st.state === 'failed') { this.step = 'networks'; throw new PhoneError(`joining ${ssid} failed: ${st.reason || 'unknown reason'}`); }
    }
    if (!this.joined) throw new PhoneError('no answer from the device about ' + ssid);
    this.step = 'done';
  }
  go(a) {
    if (a === 'connect') this.run('connecting', () => this.connect());
    else if (a === 'code') { const c = this.draft.code.trim(); this.draft.code = ''; this.run('pairing', () => this.code(c)); }
    else if (a === 'scan') this.run('scanning', () => this.scan());
    else if (a === 'join') this.run('joining', () => this.join(this.sel, this.draft.pw));
    else if (a === 'disconnect') this.p.disconnect();
  }
  render() {
    const esc = (t) => String(t).replace(/[&<>"]/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]));
    const bars = (r) => r > -55 ? '▂▄▆█' : r > -67 ? '▂▄▆' : r > -75 ? '▂▄' : '▂';
    const p = this.p, busy = this.busy;
    let h = `<h3>Phone: Bluetooth setup <small>${p.connected ? 'connected to ' + esc(p.deviceName()) : 'not connected'}</small></h3>`;
    if (this.step === 'done' && this.joined)
      h += `<div class="ok">The device joined <b>${esc(this.joined.ssid || '')}</b> (${esc(this.joined.ip || '')}). Opening its web UI...</div>`;
    else if (!p.connected && this.step !== 'joining')
      h += p.deviceName() ? `<div class="row"><div style="flex:1">Nearby: <b>${esc(p.deviceName())}</b></div><button class="act" data-a="connect"${busy ? ' disabled' : ''}>Connect</button></div>`
        : '<div class="msg">Waiting for JetKVM to appear on Bluetooth...</div>';
    else if (this.step === 'code')
      h += `<div class="msg">Enter the 6-digit code shown on the device screen.</div><div class="row"><input id="code" inputmode="numeric" maxlength="6" placeholder="123456" value="${esc(this.draft.code)}"><button class="act" data-a="code"${busy ? ' disabled' : ''}>Pair</button><button class="act sec" data-a="disconnect">Cancel</button></div>`;
    else if (this.step === 'networks' || this.step === 'joining') {
      h += '<div class="msg">Choose the network for the device:</div>';
      for (const n of this.networks)
        h += `<div class="net${this.sel === n.ssid ? ' sel' : ''}" data-ssid="${esc(n.ssid)}"><b>${esc(n.ssid)}</b><span>${n.auth === 'open' ? 'open' : '&#128274; ' + esc(n.auth)} &middot; ch ${n.channel} &middot; ${bars(n.rssi)} ${n.rssi} dBm</span></div>`;
      const net = this.networks.find((n) => n.ssid === this.sel);
      // the emulated network's password, above the field to type it in
      const known = net && KNOWN_NETWORKS.find((k) => k.ssid === net.ssid);
      if (known?.password) h += `<div class="msg pw">password: <code>${esc(known.password)}</code></div>`;
      if (net) h += `<div class="row">${net.auth === 'open' ? '<div style="flex:1" class="msg">Open network</div>' : `<input id="pw" type="password" placeholder="Password for ${esc(net.ssid)}" value="${esc(this.draft.pw)}">`}<button class="act" data-a="join"${busy ? ' disabled' : ''}>Join</button></div>`;
      h += `<div class="row"><button class="act sec" data-a="scan"${busy ? ' disabled' : ''}>Scan again</button><button class="act sec" data-a="disconnect">Disconnect</button></div>`;
    }
    if (busy) h += `<div class="msg">${esc(busy)}...</div>`;
    if (this.status && this.step === 'joining') h += `<div class="msg">Device: ${esc(this.status.state)}</div>`;
    if (this.error) h += `<div class="err">${esc(this.error)}</div>`;
    h += '<div class="info">On a real JetKVM Mini W, Wi-Fi is set up from a phone at <a href="https://jetkvm.com/wireless" target="_blank" rel="noopener">jetkvm.com/wireless</a> (Web Bluetooth), as the device screen says. This panel plays that phone: same Bluetooth protocol, code and network steps.</div>';
    h += `<details><summary>log</summary><pre>${esc(this.logs.join('\n'))}</pre></details>`;
    const focused = this.el.contains(document.activeElement) && document.activeElement.tagName === 'INPUT' ? document.activeElement.id : null;
    const open = this.el.querySelector('details')?.open;
    this.el.innerHTML = h;
    if (open) this.el.querySelector('details').open = true;
    const code = this.el.querySelector('#code'), pw = this.el.querySelector('#pw');
    if (code) { code.oninput = () => { this.draft.code = code.value; }; code.onkeydown = (e) => { if (e.key === 'Enter') this.go('code'); }; }
    if (pw) { pw.oninput = () => { this.draft.pw = pw.value; }; pw.onkeydown = (e) => { if (e.key === 'Enter') this.go('join'); }; }
    for (const b of this.el.querySelectorAll('[data-a]')) b.onclick = () => this.go(b.dataset.a);
    for (const d of this.el.querySelectorAll('[data-ssid]')) d.onclick = () => { if (this.sel !== d.dataset.ssid) this.draft.pw = ''; this.sel = d.dataset.ssid; this.render(); };
    if (focused) { const f = this.el.querySelector('#' + focused); if (f) { f.focus(); f.setSelectionRange(f.value.length, f.value.length); } }
  }
}
