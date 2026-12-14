// WebRTC for the device's web UI, in the page.
//
// The browser's own RTCPeerConnection sends UDP to the real network, where
// the emulated device is not. The UI frame gets this replacement instead,
// which speaks WebRTC to the device over the page's TCP/IP stack
// (netstack.js): ICE (STUN checks, as the controlling agent), a DTLS 1.2
// server (ECDHE-ECDSA-AES128-GCM-SHA256 with the use_srtp extension), SCTP
// with data channels (DCEP), and SRTP-protected RTP: H.264 video decoded with
// WebCodecs into a video track, Opus audio into an audio track.
//
// The device (ESP-IDF esp_peer, a libpeer derivative) answers the UI's
// offer; with "a=setup:actpass" it is the DTLS client and the SCTP client.

const te = new TextEncoder(), td = new TextDecoder();
const u8cat = (...a) => { const r = new Uint8Array(a.reduce((n, x) => n + x.length, 0)); let o = 0; for (const x of a) { r.set(x, o); o += x.length; } return r; };
const g16 = (b, o) => b[o] << 8 | b[o + 1];
const g24 = (b, o) => b[o] << 16 | b[o + 1] << 8 | b[o + 2];
const g32 = (b, o) => (b[o] << 24 | b[o + 1] << 16 | b[o + 2] << 8 | b[o + 3]) >>> 0;
const b16 = (v) => new Uint8Array([v >> 8 & 255, v & 255]);
const b24 = (v) => new Uint8Array([v >> 16 & 255, v >> 8 & 255, v & 255]);
const b32 = (v) => new Uint8Array([v >>> 24, v >> 16 & 255, v >> 8 & 255, v & 255]);
const rand = (n) => crypto.getRandomValues(new Uint8Array(n));
const hexs = (b) => Array.from(b, (x) => x.toString(16).padStart(2, '0')).join('');
const randStr = (n) => { const c = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/'; return Array.from(rand(n), (x) => c[x & 63]).join(''); };
const rtcLog = (m) => { if (new URLSearchParams(location.search).has('debug')) note('webrtc: ' + m); };

// --- CRCs ---
const crcTable = (poly) => { const t = new Uint32Array(256); for (let i = 0; i < 256; i++) { let c = i; for (let k = 0; k < 8; k++) c = c & 1 ? poly ^ (c >>> 1) : c >>> 1; t[i] = c >>> 0; } return t; };
const CRC32 = crcTable(0xedb88320), CRC32C = crcTable(0x82f63b78);
const crc = (t, b) => { let c = 0xffffffff; for (const x of b) c = t[(c ^ x) & 255] ^ (c >>> 8); return (c ^ 0xffffffff) >>> 0; };

// --- crypto helpers ---
const hmacKey = (k, hash) => crypto.subtle.importKey('raw', k, { name: 'HMAC', hash }, false, ['sign']);
const hmac = async (k, d, hash = 'SHA-256') => new Uint8Array(await crypto.subtle.sign('HMAC', await hmacKey(k, hash), d));
const sha256 = async (d) => new Uint8Array(await crypto.subtle.digest('SHA-256', d));
async function prf(secret, label, seed, n) {          // TLS 1.2 P_SHA256
  const s = u8cat(te.encode(label), seed), key = await hmacKey(secret, 'SHA-256');
  const sign = async (d) => new Uint8Array(await crypto.subtle.sign('HMAC', key, d));
  let a = s; const out = [];
  let len = 0;
  while (len < n) { a = await sign(a); const p = await sign(u8cat(a, s)); out.push(p); len += p.length; }
  return u8cat(...out).subarray(0, n);
}

// --- DER helpers for the certificate ---
function der(tag, ...content) {
  const body = u8cat(...content), n = body.length;
  const len = n < 128 ? [n] : n < 256 ? [0x81, n] : [0x82, n >> 8, n & 255];
  return u8cat(new Uint8Array([tag, ...len]), body);
}
const derInt = (b) => { let i = 0; while (i < b.length - 1 && b[i] === 0) i++; b = b.subarray(i); return der(2, b[0] & 0x80 ? u8cat([0], b) : b); };
const OID_ECDSA_SHA256 = new Uint8Array([0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x02]);
const rawSigToDer = (s) => der(0x30, derInt(s.subarray(0, 32)), derInt(s.subarray(32)));
const utcTime = (d) => der(0x17, te.encode(d.toISOString().replace(/[-:T]/g, '').slice(2, 14) + 'Z'));

let certPromise = null;
function localCert() {          // one ECDSA P-256 key and self-signed certificate per page
  return certPromise ||= (async () => {
    const kp = await crypto.subtle.generateKey({ name: 'ECDSA', namedCurve: 'P-256' }, false, ['sign']);
    const spki = new Uint8Array(await crypto.subtle.exportKey('spki', kp.publicKey));
    const name = der(0x30, der(0x31, der(0x30, new Uint8Array([0x06, 0x03, 0x55, 0x04, 0x03]), der(0x0c, te.encode('WebRTC')))));
    const now = Date.now();
    const tbs = der(0x30, der(0xa0, der(2, [2])), derInt(rand(8)), der(0x30, OID_ECDSA_SHA256), name,
                    der(0x30, utcTime(new Date(now - 86400e3)), utcTime(new Date(now + 30 * 86400e3))), name, spki);
    const sig = new Uint8Array(await crypto.subtle.sign({ name: 'ECDSA', hash: 'SHA-256' }, kp.privateKey, tbs));
    const cert = der(0x30, tbs, der(0x30, OID_ECDSA_SHA256), der(0x03, u8cat([0], rawSigToDer(sig))));
    const fp = Array.from(await sha256(cert), (x) => x.toString(16).padStart(2, '0').toUpperCase()).join(':');
    return { key: kp.privateKey, cert, fingerprint: fp };
  })();
}

// --- STUN (ICE checks) ---
const STUN_MAGIC = 0x2112a442;
async function stunBuild(type, txid, attrs, pwd) {
  let body = u8cat(...attrs.map(([t, v]) => u8cat(b16(t), b16(v.length), v, new Uint8Array((4 - v.length % 4) % 4))));
  const head = (len) => u8cat(b16(type), b16(len), b32(STUN_MAGIC), txid);
  if (pwd) {
    const mi = await hmac(te.encode(pwd), u8cat(head(body.length + 24), body), 'SHA-1');
    body = u8cat(body, b16(0x0008), b16(20), mi);
  }
  const fp = (crc(CRC32, u8cat(head(body.length + 8), body)) ^ 0x5354554e) >>> 0;
  return u8cat(head(body.length + 8), body, b16(0x8028), b16(4), b32(fp));
}
function stunParse(b) {
  const attrs = new Map();
  for (let o = 20; o + 4 <= b.length;) { const t = g16(b, o), n = g16(b, o + 2); attrs.set(t, b.subarray(o + 4, o + 4 + n)); o += 4 + ((n + 3) & ~3); }
  return { type: g16(b, 0), txid: b.slice(8, 20), attrs };
}
const xorAddr = (ip, port, txid) => {
  const a = ip.split('.').map(Number), m = b32(STUN_MAGIC);
  return u8cat([0, 1], b16(port ^ 0x2112), a.map((x, i) => x ^ m[i]));
};

// --- the DTLS 1.2 server ---
class Dtls {
  constructor(send, events) {
    this.send = send; this.ev = events;
    this.state = 'wait-hello'; this.queue = Promise.resolve();
    this.epochOut = 0; this.seqOut = 0; this.msgSeqOut = 0; this.msgSeqIn = 0;
    this.transcript = []; this.frags = new Map(); this.lastFlight = null;
  }
  input(rec) { this.queue = this.queue.then(() => this.records(rec)).catch((e) => rtcLog('DTLS error: ' + e.message)); }
  async records(b) {
    for (let o = 0; o + 13 <= b.length;) {
      const type = b[o], epoch = g16(b, o + 3), len = g16(b, o + 11);
      const seq = b.slice(o + 3, o + 11), body = b.subarray(o + 13, o + 13 + len);
      o += 13 + len;
      let data = body;
      if (epoch > 0) {
        if (!this.keys) continue;
        const nonce = u8cat(this.keys.clientIv, body.subarray(0, 8));
        const aad = u8cat(seq, [type], [0xfe, 0xfd], b16(len - 24));
        try {
          data = new Uint8Array(await crypto.subtle.decrypt({ name: 'AES-GCM', iv: nonce, additionalData: aad, tagLength: 128 },
                                                            this.keys.clientKey, body.subarray(8)));
        } catch { rtcLog('DTLS: bad record'); continue; }
      }
      if (type === 22) await this.handshake(data);
      else if (type === 20) this.peerCcs = true;
      else if (type === 23 && this.state === 'open') this.ev.data(data);
      else if (type === 21) { rtcLog('DTLS alert ' + data[0] + '/' + data[1]); if (data[1] === 0) this.ev.closed(); }
    }
  }
  async handshake(b) {
    for (let o = 0; o + 12 <= b.length;) {
      const mt = b[o], len = g24(b, o + 1), mseq = g16(b, o + 4), foff = g24(b, o + 6), flen = g24(b, o + 9);
      const frag = b.subarray(o + 12, o + 12 + flen);
      o += 12 + flen;
      if (mseq < this.msgSeqIn) {                     // a retransmission: the peer lost our flight
        if (this.lastFlight && mt !== 20) this.resendFlight();
        continue;
      }
      let m = this.frags.get(mseq);
      if (!m) this.frags.set(mseq, m = { type: mt, body: new Uint8Array(len), got: 0 });
      m.body.set(frag, foff); m.got += flen;
      while (this.frags.has(this.msgSeqIn) && this.frags.get(this.msgSeqIn).got >= this.frags.get(this.msgSeqIn).body.length) {
        const msg = this.frags.get(this.msgSeqIn); this.frags.delete(this.msgSeqIn);
        const full = u8cat([msg.type], b24(msg.body.length), b16(this.msgSeqIn), b24(0), b24(msg.body.length), msg.body);
        this.msgSeqIn++;
        await this.message(msg.type, msg.body, full);
      }
    }
  }
  async message(type, body, full) {
    if (type === 1 && this.state === 'wait-hello') {               // ClientHello
      this.transcript.push(full);
      this.clientRandom = body.slice(2, 34);
      let o = 34; o += 1 + body[o];                                  // session id
      o += 1 + body[o];                                              // cookie
      const ncs = g16(body, o); const suites = []; for (let i = 0; i < ncs; i += 2) suites.push(g16(body, o + 2 + i)); o += 2 + ncs;
      o += 1 + body[o];                                              // compression
      const exts = new Map();
      if (o + 2 <= body.length) { const end = o + 2 + g16(body, o); o += 2; while (o + 4 <= end) { exts.set(g16(body, o), body.subarray(o + 4, o + 4 + g16(body, o + 2))); o += 4 + g16(body, o + 2); } }
      if (!suites.includes(0xc02b)) throw new Error('no ECDHE-ECDSA-AES128-GCM-SHA256 offered');
      const srtp = exts.get(0x000e);
      let profile = 1;
      if (srtp) { const ps = []; for (let i = 0; i < g16(srtp, 0); i += 2) ps.push(g16(srtp, 2 + i)); profile = ps.includes(1) ? 1 : ps[0]; }
      this.srtpProfile = profile;
      await this.serverFlight(exts.has(0xff01) || suites.includes(0x00ff), srtp !== undefined);
    } else if (type === 16 && this.state === 'wait-finished') {     // ClientKeyExchange
      this.transcript.push(full);
      const point = body.subarray(1, 1 + body[0]);
      const peer = await crypto.subtle.importKey('raw', point, { name: 'ECDH', namedCurve: 'P-256' }, false, []);
      const pms = new Uint8Array(await crypto.subtle.deriveBits({ name: 'ECDH', public: peer }, this.ecdh.privateKey, 256));
      this.master = await prf(pms, 'master secret', u8cat(this.clientRandom, this.serverRandom), 48);
      const kb = await prf(this.master, 'key expansion', u8cat(this.serverRandom, this.clientRandom), 40);
      const imp = (k) => crypto.subtle.importKey('raw', k, 'AES-GCM', false, ['encrypt', 'decrypt']);
      this.keys = { clientKey: await imp(kb.subarray(0, 16)), serverKey: await imp(kb.subarray(16, 32)),
                    clientIv: kb.slice(32, 36), serverIv: kb.slice(36, 40) };
    } else if (type === 20 && this.state === 'wait-finished') {     // client Finished
      const expect = await prf(this.master, 'client finished', await sha256(u8cat(...this.transcript)), 12);
      if (hexs(expect) !== hexs(body)) throw new Error('bad client Finished');
      this.transcript.push(full);
      const verify = await prf(this.master, 'server finished', await sha256(u8cat(...this.transcript)), 12);
      const ccs = this.record(20, new Uint8Array([1]));
      this.epochOut = 1; this.seqOut = 0;
      const fin = await this.recordEnc(22, this.hsMsg(20, verify));
      this.lastFlight = [ccs, fin];
      this.send(u8cat(ccs, fin));
      this.state = 'open';
      const keyLen = 16, saltLen = 14;
      const km = await prf(this.master, 'EXTRACTOR-dtls_srtp', u8cat(this.clientRandom, this.serverRandom), 2 * (keyLen + saltLen));
      this.ev.open({ clientKey: km.slice(0, 16), serverKey: km.slice(16, 32), clientSalt: km.slice(32, 46), serverSalt: km.slice(46, 60), profile: this.srtpProfile });
    }
  }
  hsMsg(type, body) {
    const m = u8cat([type], b24(body.length), b16(this.msgSeqOut++), b24(0), b24(body.length), body);
    return m;
  }
  record(type, frag) {
    const r = u8cat([type, 0xfe, 0xfd], b16(this.epochOut), b16(0), b32(this.seqOut++), b16(frag.length), frag);
    return r;
  }
  async recordEnc(type, plain) {
    const seq = u8cat(b16(this.epochOut), b16(0), b32(this.seqOut));
    const explicit = seq;
    const aad = u8cat(seq, [type, 0xfe, 0xfd], b16(plain.length));
    const ct = new Uint8Array(await crypto.subtle.encrypt({ name: 'AES-GCM', iv: u8cat(this.keys.serverIv, explicit), additionalData: aad, tagLength: 128 },
                                                          this.keys.serverKey, plain));
    return this.record(type, u8cat(explicit, ct));
  }
  async sendData(plain) { if (this.state === 'open') this.send(await this.recordEnc(23, plain)); }
  sendDataQueued(plain) { this.queue = this.queue.then(() => this.sendData(plain)).catch((e) => rtcLog('DTLS send: ' + e.message)); }
  resendFlight() { for (const r of this.lastFlight) this.send(r); }
  async serverFlight(reneg, useSrtp) {
    const { key, cert } = await localCert();
    this.serverRandom = rand(32);
    this.ecdh = await crypto.subtle.generateKey({ name: 'ECDH', namedCurve: 'P-256' }, true, ['deriveBits']);
    const pub = new Uint8Array(await crypto.subtle.exportKey('raw', this.ecdh.publicKey));
    const ext = [];
    if (reneg) ext.push(u8cat(b16(0xff01), b16(1), [0]));
    ext.push(u8cat(b16(0x000b), b16(2), [1, 0]));                    // ec_point_formats: uncompressed
    if (useSrtp) ext.push(u8cat(b16(0x000e), b16(5), b16(2), b16(this.srtpProfile), [0]));
    const extb = u8cat(...ext);
    const sh = u8cat([0xfe, 0xfd], this.serverRandom, [0], b16(0xc02b), [0], b16(extb.length), extb);
    const cl = u8cat(b24(cert.length), cert);
    const certMsg = u8cat(b24(cl.length), cl);
    const params = u8cat([3], b16(23), [pub.length], pub);
    const sig = new Uint8Array(await crypto.subtle.sign({ name: 'ECDSA', hash: 'SHA-256' }, key, u8cat(this.clientRandom, this.serverRandom, params)));
    const sigDer = rawSigToDer(sig);
    const ske = u8cat(params, [4, 3], b16(sigDer.length), sigDer);
    const msgs = [this.hsMsg(2, sh), this.hsMsg(11, certMsg), this.hsMsg(12, ske), this.hsMsg(14, new Uint8Array(0))];
    this.transcript.push(...msgs);
    // one record per message, packed into datagrams under ~1100 bytes
    const recs = msgs.map((m) => this.record(22, m));
    this.lastFlight = [];
    let dgram = [];
    for (const r of recs) {
      if (dgram.length && dgram.reduce((n, x) => n + x.length, 0) + r.length > 1100) { this.lastFlight.push(u8cat(...dgram)); dgram = []; }
      dgram.push(r);
    }
    if (dgram.length) this.lastFlight.push(u8cat(...dgram));
    for (const d of this.lastFlight) this.send(d);
    this.state = 'wait-finished';
  }
}

// --- SCTP (server side of the association) ---
class Sctp {
  constructor(send, ev) {
    this.send = send; this.ev = ev;
    this.myTag = g32(rand(4), 0) || 1; this.peerTag = 0; this.tsn = g32(rand(4), 0);
    this.peerTsn = null; this.state = 'closed';
    this.inFrags = new Map(); this.unacked = new Map(); this.streamSeq = new Map();
    this.ports = [5000, 5000];
  }
  packet(chunks) {
    const p = u8cat(b16(this.ports[0]), b16(this.ports[1]), b32(this.peerTag), b32(0), ...chunks);
    const c = crc(CRC32C, p);
    p[8] = c & 255; p[9] = c >> 8 & 255; p[10] = c >> 16 & 255; p[11] = c >>> 24;
    this.send(p);
  }
  chunk(type, flags, body) { const c = u8cat([type, flags], b16(4 + body.length), body); return u8cat(c, new Uint8Array((4 - c.length % 4) % 4)); }
  input(p) {
    if (p.length < 12) return;
    this.ports = [g16(p, 2), g16(p, 0)];
    let sack = false;
    for (let o = 12; o + 4 <= p.length;) {
      const type = p[o], flags = p[o + 1], len = g16(p, o + 2), body = p.subarray(o + 4, o + len);
      o += (len + 3) & ~3;
      if (len < 4) break;
      if (type === 1) {                                   // INIT
        this.peerTag = g32(body, 0); this.peerTsn = (g32(body, 12) - 1) >>> 0;
        const cookie = rand(16);
        const params = u8cat(b16(7), b16(4 + cookie.length), cookie, b16(0x8008), b16(6), [192, 130], [0, 0]);
        this.packet([this.chunk(2, 0, u8cat(b32(this.myTag), b32(0x100000), b16(1024), b16(1024), b32(this.tsn), params))]);
      } else if (type === 10) {                           // COOKIE ECHO
        this.packet([this.chunk(11, 0, new Uint8Array(0))]);
        if (this.state !== 'open') { this.state = 'open'; this.wasOpen = true; this.ev.open(); }
      } else if (type === 0) {                            // DATA
        this.data(flags, body); sack = true;
      } else if (type === 3) {                            // SACK
        const cum = g32(body, 0);
        for (const t of [...this.unacked.keys()]) if (((t - cum) | 0) <= 0) this.unacked.delete(t);
      } else if (type === 4) this.packet([this.chunk(5, 0, body)]);   // HEARTBEAT
      else if (type === 6 || type === 7) { this.state = 'closed'; this.ev.closed(); }
      else if (type === 130) this.ev.reconfig?.(body);
    }
    if (sack) this.packet([this.chunk(3, 0, u8cat(b32(this.peerTsn), b32(0x100000), b16(0), b16(0)))]);
  }
  data(flags, b) {
    const tsn = g32(b, 0), sid = g16(b, 4), ppid = g32(b, 8), payload = b.slice(12);
    if (((tsn - this.peerTsn) | 0) <= 0) return;                  // duplicate
    if (tsn === ((this.peerTsn + 1) >>> 0)) this.peerTsn = tsn;
    else this.peerTsn = tsn;                                       // lossless link: accept and move on
    const key = sid;
    let f = this.inFrags.get(key);
    if (flags & 2) f = { ppid, parts: [] };                       // B
    if (!f) return;
    f.parts.push(payload); this.inFrags.set(key, f);
    if (flags & 1) { this.inFrags.delete(key); this.ev.message(sid, f.ppid, u8cat(...f.parts)); }   // E
  }
  sendMsg(sid, ppid, data, unordered = false) {
    const max = 1100;
    let seq = this.streamSeq.get(sid) || 0;
    const n = Math.max(1, Math.ceil(data.length / max));
    for (let i = 0; i < n; i++) {
      const part = data.subarray(i * max, (i + 1) * max);
      const flags = (i === 0 ? 2 : 0) | (i === n - 1 ? 1 : 0) | (unordered ? 4 : 0);
      const c = this.chunk(0, flags, u8cat(b32(this.tsn), b16(sid), b16(seq), b32(ppid), part));
      this.unacked.set(this.tsn, c);
      this.tsn = (this.tsn + 1) >>> 0;
      this.packet([c]);
    }
    if (!unordered) this.streamSeq.set(sid, (seq + 1) & 0xffff);
  }
}

// --- SRTP (AES_CM_128_HMAC_SHA1_80/32 receive side) ---
class SrtpIn {
  constructor(key, salt, tagLen) { this.tagLen = tagLen; this.ready = this.init(key, salt); this.roc = new Map(); }
  async init(key, salt) {
    const mk = await crypto.subtle.importKey('raw', key, 'AES-CTR', false, ['encrypt']);
    const derive = async (label, n) => {
      const iv = new Uint8Array(16); iv.set(salt, 0); iv[7] ^= label;
      return new Uint8Array(await crypto.subtle.encrypt({ name: 'AES-CTR', counter: iv, length: 16 }, mk, new Uint8Array(n)));
    };
    this.key = await crypto.subtle.importKey('raw', await derive(0, 16), 'AES-CTR', false, ['encrypt']);
    this.salt = await derive(2, 14);
  }
  async decrypt(p) {
    await this.ready;
    const cc = p[0] & 15, ext = p[0] & 16;
    let h = 12 + cc * 4;
    if (ext) h += 4 + g16(p, h + 2) * 4;
    const seq = g16(p, 2), ssrc = g32(p, 8);
    let st = this.roc.get(ssrc);
    if (!st) this.roc.set(ssrc, st = { roc: 0, last: seq });
    let roc = st.roc;
    if (seq < 0x1000 && st.last > 0xf000) roc = st.roc + 1;
    else if (seq > 0xf000 && st.last < 0x1000) roc = st.roc - 1;
    if (roc > st.roc || (roc === st.roc && seq > st.last)) { st.roc = roc; st.last = seq; }
    const iv = new Uint8Array(16); iv.set(this.salt, 0);
    const s = b32(ssrc); for (let i = 0; i < 4; i++) iv[4 + i] ^= s[i];
    const idx = u8cat(b32(roc >>> 0), b16(seq)); for (let i = 0; i < 6; i++) iv[8 + i] ^= idx[i];
    const enc = p.subarray(h, p.length - this.tagLen);
    const plain = new Uint8Array(await crypto.subtle.encrypt({ name: 'AES-CTR', counter: iv, length: 16 }, this.key, enc));
    return { pt: p[1] & 127, marker: p[1] >> 7, seq, ts: g32(p, 4), ssrc, payload: plain };
  }
}

// --- H.264 RTP to frames, decoded into a video track ---
class VideoSink {
  constructor() {
    this.canvas = document.createElement('canvas'); this.canvas.width = 1280; this.canvas.height = 720;
    this.ctx = this.canvas.getContext('2d');
    if (typeof MediaStreamTrackGenerator === 'function') {
      this.gen = new MediaStreamTrackGenerator({ kind: 'video' });
      this.writer = this.gen.writable.getWriter();
      this.track = this.gen;
    } else this.track = this.canvas.captureStream(60).getVideoTracks()[0];
    this.nals = []; this.lastSeq = -1; this.waitKey = true; this.frames = 0; this.bytes = 0;
    this.makeDecoder();
  }
  makeDecoder() {
    this.dec = new VideoDecoder({
      output: (f) => {
        this.frames++; this.width = f.displayWidth; this.height = f.displayHeight;
        if (this.writer) this.writer.write(f).catch(() => f.close());
        else {
          if (this.canvas.width !== f.displayWidth) { this.canvas.width = f.displayWidth; this.canvas.height = f.displayHeight; }
          this.ctx.drawImage(f, 0, 0); f.close();
        }
      },
      error: (e) => { rtcLog('video decoder: ' + e.message); this.waitKey = true; this.makeDecoder(); },
    });
    this.configured = false;
  }
  rtp(r) {
    this.bytes += r.payload.length;
    if (this.lastSeq >= 0 && r.seq !== ((this.lastSeq + 1) & 0xffff)) { this.nals = []; this.waitKey = true; }
    this.lastSeq = r.seq;
    const p = r.payload, t = p[0] & 31;
    if (t >= 1 && t <= 23) this.nals.push(p);
    else if (t === 24) { for (let o = 1; o + 2 <= p.length;) { const n = g16(p, o); this.nals.push(p.subarray(o + 2, o + 2 + n)); o += 2 + n; } }
    else if (t === 28) {
      const fu = p[1];
      if (fu & 0x80) this.fu = [new Uint8Array([(p[0] & 0xe0) | (fu & 31)]), p.subarray(2)];
      else if (this.fu) this.fu.push(p.subarray(2));
      if ((fu & 0x40) && this.fu) { this.nals.push(u8cat(...this.fu)); this.fu = null; }
    }
    if (!r.marker) return;
    const nals = this.nals; this.nals = [];
    const key = nals.some((n) => (n[0] & 31) === 5 || (n[0] & 31) === 7);
    if (this.waitKey && !key) return;
    const sps = nals.find((n) => (n[0] & 31) === 7);
    if (!this.configured || (sps && this.dec.state !== 'configured')) {
      if (!sps) return;
      const codec = 'avc1.' + hexs(sps.subarray(1, 4));
      this.dec.configure({ codec, optimizeForLatency: true });
      this.configured = true;
    }
    this.waitKey = false;
    const data = u8cat(...nals.flatMap((n) => [new Uint8Array([0, 0, 0, 1]), n]));
    try { this.dec.decode(new EncodedVideoChunk({ type: key ? 'key' : 'delta', timestamp: r.ts / 90 * 1000, data })); }
    catch (e) { rtcLog('decode: ' + e.message); this.waitKey = true; }
  }
  close() { try { this.dec.close(); } catch { /* closed */ } this.track.stop?.(); }
}

class AudioSink {
  constructor() {
    this.ctx = new AudioContext({ sampleRate: 48000 });
    this.dest = this.ctx.createMediaStreamDestination();
    this.track = this.dest.stream.getAudioTracks()[0];
    this.next = 0; this.lead = 0.15;
    this.dec = new AudioDecoder({
      output: (a) => {
        // A jitter buffer: packets come every 20 ms, give or take the
        // emulator's pace. Start `lead` ahead; each underrun (a gap) makes
        // the buffer 50 ms longer, up to 400 ms, and the sound after a gap
        // fades in over 3 ms instead of starting with a click.
        const n = a.numberOfFrames, ch = a.numberOfChannels;
        const buf = this.ctx.createBuffer(ch, n, a.sampleRate);
        const now = this.ctx.currentTime;
        let restart = false;
        if (this.next < now) { if (this.next) this.lead = Math.min(this.lead + 0.05, 0.4); restart = true; }
        else if (this.next > now + this.lead + 0.3) restart = true;     // far behind: catch up
        if (restart) this.next = now + this.lead;
        const fade = restart ? Math.min(n, Math.round(a.sampleRate * 0.003)) : 0;
        for (let c = 0; c < ch; c++) {
          const d = new Float32Array(n);
          a.copyTo(d, { planeIndex: c, format: 'f32-planar' });
          for (let i = 0; i < fade; i++) d[i] *= i / fade;
          buf.copyToChannel(d, c);
        }
        a.close();
        const src = this.ctx.createBufferSource(); src.buffer = buf; src.connect(this.dest);
        src.start(this.next); this.next += n / buf.sampleRate;
      },
      error: (e) => rtcLog('audio decoder: ' + e.message),
    });
    this.dec.configure({ codec: 'opus', sampleRate: 48000, numberOfChannels: 2 });
  }
  rtp(r) {
    this.ctx.resume().catch(() => {});
    try { this.dec.decode(new EncodedAudioChunk({ type: 'key', timestamp: r.ts / 48 * 1000, data: r.payload })); } catch { /* skip */ }
  }
  close() { try { this.dec.close(); this.ctx.close(); } catch { /* closed */ } }
}

// --- the RTCPeerConnection replacement ---
// The video is decoded here (WebCodecs), not by the browser's WebRTC, which
// may lack H.264 (Firefox without its OpenH264 plugin): offer H.264 in any
// case, first, as the device sends nothing else.
function withH264(sdp) {
  const parts = sdp.split(/\r\n(?=m=)/);
  const v = parts.findIndex((p) => p.startsWith('m=video'));
  if (v < 0 || /a=rtpmap:\d+ H264\//i.test(parts[v])) return sdp;
  const used = new Set([...sdp.matchAll(/a=rtpmap:(\d+) /g)].map((m) => +m[1]));
  let pt = 102;
  while (used.has(pt)) pt = pt >= 127 ? 96 : pt + 1;
  const lines = parts[v].split('\r\n');
  lines[0] = lines[0].replace(/^(m=video \d+ \S+)/, `$1 ${pt}`);
  const at = lines.findIndex((l) => l.startsWith('a=rtpmap:'));
  lines.splice(at < 0 ? lines.length : at, 0, `a=rtpmap:${pt} H264/90000`,
    `a=fmtp:${pt} level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f`,
    `a=rtcp-fb:${pt} nack`, `a=rtcp-fb:${pt} nack pli`, `a=rtcp-fb:${pt} ccm fir`);
  parts[v] = lines.join('\r\n');
  return parts.join('\r\n');
}

function installRtcShim(win, page) {
  const W = win;
  // the UI checks that the browser can receive H.264: it can, through WebCodecs
  const caps = W.RTCRtpReceiver?.getCapabilities?.bind(W.RTCRtpReceiver);
  if (caps && typeof VideoDecoder === 'function') {
    W.RTCRtpReceiver.getCapabilities = (kind) => {
      const c = caps(kind);
      if (kind !== 'video' || !c || c.codecs.some((x) => /h264/i.test(x.mimeType))) return c;
      return { ...c, codecs: [{ mimeType: 'video/H264', clockRate: 90000,
        sdpFmtpLine: 'level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f' }, ...c.codecs] };
    };
  }
  class Emitter {
    constructor() { this._l = {}; }
    addEventListener(t, f) { (this._l[t] ||= []).push(f); }
    removeEventListener(t, f) { this._l[t] = (this._l[t] || []).filter((x) => x !== f); }
    dispatch(t, ev) { if (!(ev instanceof Event) && !(ev instanceof W.Event)) { ev.type ||= t; ev.target ||= this; ev.currentTarget = this; } try { this['on' + t]?.(ev); } catch (e) { console.error(e); } for (const f of this._l[t] || []) { try { f.call(this, ev); } catch (e) { console.error(e); } } }
    dispatchEvent(ev) { this.dispatch(ev.type, ev); return true; }
  }

  class DataChannel extends Emitter {
    constructor(pc, label, opts = {}) {
      super();
      Object.assign(this, { pc, label, ordered: opts.ordered !== false, maxRetransmits: opts.maxRetransmits ?? null,
        maxPacketLifeTime: opts.maxPacketLifeTime ?? null, protocol: opts.protocol || '', negotiated: !!opts.negotiated,
        id: null, readyState: 'connecting', binaryType: 'blob', bufferedAmount: 0, bufferedAmountLowThreshold: 0 });
    }
    send(d) {
      if (this.readyState !== 'open') throw new W.DOMException('RTCDataChannel is not open', 'InvalidStateError');
      let bytes, ppid;
      if (typeof d === 'string') { bytes = te.encode(d); ppid = bytes.length ? 51 : 56; }
      else if (d instanceof W.Blob || d instanceof Blob) { d.arrayBuffer().then((b) => this.send(b)); return; }
      else { bytes = ArrayBuffer.isView(d) ? new Uint8Array(d.buffer, d.byteOffset, d.byteLength).slice() : new Uint8Array(d).slice(); ppid = bytes.length ? 53 : 57; }
      this.pc._sctpSend(this.id, ppid, bytes.length ? bytes : new Uint8Array(1), !this.ordered);
    }
    close() {
      if (this.readyState === 'closed') return;
      this.readyState = 'closed';
      setTimeout(() => this.dispatch('close', {}), 0);
    }
    _open() { this.readyState = 'open'; this.dispatch('open', {}); }
    _message(ppid, data) {
      let v;
      if (ppid === 51 || ppid === 56) v = ppid === 56 ? '' : td.decode(data);
      else { const ab = new W.ArrayBuffer(ppid === 57 ? 0 : data.length); new W.Uint8Array(ab).set(ppid === 57 ? [] : data); v = this.binaryType === 'arraybuffer' ? ab : new W.Blob([ab]); }
      this.dispatch('message', { type: 'message', data: v, target: this, currentTarget: this, origin: '', lastEventId: '', ports: [] });
    }
  }

  class PeerConnection extends Emitter {
    constructor(config = {}) {
      super();
      this.config = config;
      this.connectionState = 'new'; this.iceConnectionState = 'new'; this.iceGatheringState = 'new'; this.signalingState = 'stable';
      this.localDescription = null; this.remoteDescription = null; this.currentLocalDescription = null; this.currentRemoteDescription = null;
      this.ufrag = randStr(4); this.pwd = randStr(24); this.tie = rand(8);
      this.transceivers = []; this.channels = []; this.nextSid = 1; this.remoteCands = [];
      this.template = new RTCPeerConnection();       // a real one, only to write the SDP offer
      this.assoc = null; this.dtls = null; this.sctpTransport = null; this.udp = null; this.closed = false;
      this.stats = { bytes: 0, packets: 0 };
      rtcLog('new RTCPeerConnection');
    }
    getConfiguration() { return this.config; }
    addTransceiver(kind, init = {}) {
      const k = typeof kind === 'string' ? kind : kind.kind;
      this.template.addTransceiver(k, init);
      const t = { kind: k, mid: null, direction: init.direction || 'sendrecv', currentDirection: null,
                  receiver: { track: null, getStats: async () => new Map(), getSynchronizationSources: () => [], getContributingSources: () => [] },
                  sender: { track: null, replaceTrack: async () => {}, getParameters: () => ({ encodings: [] }), setParameters: async () => {}, getStats: async () => new Map(), dtmf: null },
                  setCodecPreferences() {}, stop() {} };
      this.transceivers.push(t);
      setTimeout(() => this._negotiation(), 0);
      return t;
    }
    getTransceivers() { return this.transceivers; }
    getReceivers() { return this.transceivers.map((t) => t.receiver); }
    getSenders() { return this.transceivers.map((t) => t.sender); }
    addTrack(track) { const t = this.addTransceiver(track.kind); t.sender.track = track; return t.sender; }
    removeTrack() {}
    createDataChannel(label, opts) {
      if (!this.channels.length) this.template.createDataChannel('x');
      const dc = new DataChannel(this, label, opts);
      dc.id = this.nextSid; this.nextSid += 2;            // odd: we are the DTLS server
      this.channels.push(dc);
      if (this.assoc?.state === 'open') this._openChannel(dc);
      setTimeout(() => this._negotiation(), 0);
      return dc;
    }
    _negotiation() { if (!this.negotiated && !this.closed) { this.negotiated = true; this.dispatch('negotiationneeded', {}); } }
    async createOffer() {
      const { fingerprint } = await localCert();
      const o = await this.template.createOffer();
      let sdp = o.sdp.replace(/\r\n/g, '\n').split('\n').filter((l) => !/^a=(candidate|end-of-candidates)/.test(l))
        .map((l) => /^a=ice-ufrag:/.test(l) ? 'a=ice-ufrag:' + this.ufrag : /^a=ice-pwd:/.test(l) ? 'a=ice-pwd:' + this.pwd
          : /^a=fingerprint:/.test(l) ? 'a=fingerprint:sha-256 ' + fingerprint : /^a=setup:/.test(l) ? 'a=setup:actpass' : l).join('\r\n');
      return { type: 'offer', sdp: withH264(sdp) };
    }
    async createAnswer() { throw new W.DOMException('not supported in the emulated page', 'NotSupportedError'); }
    _desc(d) { return d && { type: d.type, sdp: d.sdp, toJSON() { return { type: this.type, sdp: this.sdp }; } }; }
    async setLocalDescription(d) {
      if (!d) d = await this.createOffer();
      this.localDescription = this.currentLocalDescription = this._desc(d);
      this.signalingState = 'have-local-offer'; this.dispatch('signalingstatechange', {});
      this.mids = [...d.sdp.matchAll(/^a=mid:(\S+)/gm)].map((m) => m[1]);
      this.transceivers.forEach((t, i) => { t.mid = this.mids[i] ?? null; });
      if (!this.udp) {
        this.udp = page.net.udpBind((data, ip, port) => this._udp(data, ip, port));
        this.iceGatheringState = 'gathering'; this.dispatch('icegatheringstatechange', {});
        setTimeout(() => {
          const c = `candidate:1 1 udp 2122260223 ${HOST_IP} ${this.udp.port} typ host generation 0 ufrag ${this.ufrag}`;
          const cand = { candidate: c, sdpMid: this.mids[0] || '0', sdpMLineIndex: 0, usernameFragment: this.ufrag,
                         toJSON() { return { candidate: this.candidate, sdpMid: this.sdpMid, sdpMLineIndex: this.sdpMLineIndex, usernameFragment: this.usernameFragment }; } };
          this.dispatch('icecandidate', { candidate: cand });
          this.iceGatheringState = 'complete'; this.dispatch('icegatheringstatechange', {});
          this.dispatch('icecandidate', { candidate: null });
        }, 10);
      }
    }
    async setRemoteDescription(d) {
      this.remoteDescription = this.currentRemoteDescription = this._desc(d);
      this.signalingState = 'stable'; this.dispatch('signalingstatechange', {});
      const sdp = d.sdp;
      this.rUfrag = /a=ice-ufrag:(\S+)/.exec(sdp)?.[1]; this.rPwd = /a=ice-pwd:(\S+)/.exec(sdp)?.[1];
      const section = (kind) => sdp.split(/\r?\nm=/).find((s) => s.startsWith(kind));
      const pt = (kind, codec) => { const s = section(kind); const m = s && new RegExp('a=rtpmap:(\\d+) ' + codec, 'i').exec(s); return m ? +m[1] : null; };
      this.videoPt = pt('video', 'H264'); this.audioPt = pt('audio', 'opus');
      for (const m of sdp.matchAll(/a=(candidate:\S+ \d+ udp \d+ [\d.]+ \d+ typ \S+.*)/gi)) this._cand(m[1]);
      this.transceivers.forEach((t) => { t.currentDirection = t.direction; });
      rtcLog(`answer: video pt ${this.videoPt}, audio pt ${this.audioPt}`);
      this._setIce('checking');
      this._checks();
    }
    async addIceCandidate(c) { if (c && (c.candidate || typeof c === 'string')) this._cand((c.candidate || c).replace(/^a=/, '')); }
    _cand(s) {
      const f = s.split(/\s+/);
      if (f.length < 8 || !/udp/i.test(f[2])) return;
      const ip = f[4], port = +f[5];
      if (!/^\d+\.\d+\.\d+\.\d+$/.test(ip) || this.remoteCands.some((c) => c.ip === ip && c.port === port)) return;
      this.remoteCands.push({ ip, port });
      rtcLog(`remote candidate ${ip}:${port}`);
      this._checks();
    }
    // RTCSctpTransport: the UI polls pc.sctp.state === 'connected' and drops
    // the session if it has not seen it after 10 s
    get sctp() {
      if (!this.assoc) return null;
      const a = this.assoc.state;
      const st = this.closed || (a === 'closed' && this.assoc.wasOpen) ? 'closed' : a === 'open' ? 'connected' : 'connecting';
      this.sctpTransport ||= { transport: null, maxMessageSize: 262144, maxChannels: 65535, onstatechange: null,
                               addEventListener() {}, removeEventListener() {} };
      this.sctpTransport.state = st;
      return this.sctpTransport;
    }
    _setIce(s) { if (this.iceConnectionState !== s) { this.iceConnectionState = s; this.dispatch('iceconnectionstatechange', {}); } }
    _setConn(s) { if (this.connectionState !== s) { this.connectionState = s; rtcLog('connection ' + s); this.dispatch('connectionstatechange', {}); } }
    async _checks() {
      if (this.checking || !this.rPwd || this.closed) return;
      this.checking = true;
      for (let n = 0; !this.closed; n++) {
        for (const c of this.remoteCands.filter((c) => c.ip === GUEST_IP)) {
          const req = await stunBuild(0x0001, rand(12), [
            [0x0006, te.encode(`${this.rUfrag}:${this.ufrag}`)], [0x0024, b32(1853824767)],
            [0x802a, this.tie], [0x0025, new Uint8Array(0)]], this.rPwd);
          this.udp.send(req, c.ip, c.port);
        }
        await new Promise((r) => setTimeout(r, this.selected ? 2500 : n < 20 ? 100 : 500));
        if (!this.selected && n > 300) { this._setIce('failed'); this._setConn('failed'); break; }
      }
    }
    async _udp(d, ip, port) {
      if (this.closed || !d.length) return;
      const b = d[0];
      if (b < 4) {                                   // STUN
        const m = stunParse(d);
        if (m.type === 0x0001) {
          const rsp = await stunBuild(0x0101, m.txid, [[0x0020, xorAddr(ip, port, m.txid)]], this.pwd);
          this.udp.send(rsp, ip, port);
        } else if (m.type === 0x0101 && !this.selected) {
          this.selected = { ip, port };
          rtcLog(`ICE connected to ${ip}:${port}`);
          this._setIce('connected');
          this._setConn('connecting');
          this._startDtls();
        }
      } else if (b >= 20 && b < 64) {
        if (!this.dtls) { this.selected ||= { ip, port }; this._startDtls(); }
        this.dtls.input(d);
      } else if (b >= 128 && b < 192) {
        const pt = d[1] & 127;
        if (pt >= 64 && pt <= 95) return;           // RTCP
        this._rtp(d);
      }
    }
    _startDtls() {
      if (this.dtls) return;
      const send = (p) => this.udp.send(p, this.selected.ip, this.selected.port);
      this.dtls = new Dtls(send, {
        open: (keys) => {
          rtcLog('DTLS connected, SRTP profile ' + keys.profile);
          this.srtp = new SrtpIn(keys.clientKey, keys.clientSalt, keys.profile === 2 ? 4 : 10);
          this.assoc = new Sctp((p) => this.dtls.sendDataQueued(p), {
            open: () => { rtcLog('SCTP connected'); this._setConn('connected'); for (const dc of this.channels) this._openChannel(dc); },
            message: (sid, ppid, data) => this._sctpMessage(sid, ppid, data),
            closed: () => this._fail(),
          });
        },
        data: (d) => this.assoc?.input(d),
        closed: () => this._fail(),
      });
    }
    _openChannel(dc) {
      if (dc.readyState !== 'connecting' || dc.opening) return;
      dc.opening = true;
      const label = te.encode(dc.label), proto = te.encode(dc.protocol);
      let ctype = 0, param = 0;
      if (dc.maxRetransmits !== null) { ctype = 1; param = dc.maxRetransmits; }
      else if (dc.maxPacketLifeTime !== null) { ctype = 2; param = dc.maxPacketLifeTime; }
      if (!dc.ordered) ctype |= 0x80;
      this.assoc.sendMsg(dc.id, 50, u8cat([3, ctype], b16(0), b32(param), b16(label.length), b16(proto.length), label, proto));
    }
    _sctpMessage(sid, ppid, data) {
      const dc = this.channels.find((c) => c.id === sid);
      if (ppid === 50) {
        if (data[0] === 2 && dc && dc.readyState === 'connecting') dc._open();
        else if (data[0] === 3) {                   // the device opened a channel
          const ll = g16(data, 8), label = td.decode(data.subarray(12, 12 + ll));
          const n = new DataChannel(this, label, {}); n.id = sid; this.channels.push(n);
          this.assoc.sendMsg(sid, 50, new Uint8Array([2]));
          n.readyState = 'open';
          this.dispatch('datachannel', { channel: n });
          n.dispatch('open', {});
        }
        return;
      }
      if (dc && dc.readyState === 'open') dc._message(ppid, data);
    }
    _sctpSend(sid, ppid, data, unordered) { this.assoc?.sendMsg(sid, ppid, data, unordered); }
    // Each packet is decrypted as it comes, but handed on in the order it
    // came: WebCrypto may finish its operations in another order (Firefox
    // does, about one in ten), which would reorder the audio frames and
    // break the video until its next key frame.
    _rtp(d) {
      if (!this.srtp) return;
      const r = this.srtp.decrypt(d).catch(() => null);
      this.rtpChain = (this.rtpChain || Promise.resolve()).then(async () => {
        const p = await r;
        if (p && !this.closed) this._rtpPlain(d, p);
      }).catch((e) => rtcLog('RTP: ' + e.message));
    }
    _rtpPlain(d, r) {
      this.stats.packets++; this.stats.bytes += d.length;
      if (r.pt === this.videoPt) {
        if (!this.video) {
          this.video = new VideoSink();
          const t = this.transceivers.find((x) => x.kind === 'video');
          if (t) t.receiver.track = this.video.track;
          rtcLog('video track');
          this.dispatch('track', { track: this.video.track, streams: [], receiver: t?.receiver, transceiver: t });
        }
        this.video.rtp(r);
      } else if (r.pt === this.audioPt) {
        if (!this.audio) {
          this.audio = new AudioSink();
          const t = this.transceivers.find((x) => x.kind === 'audio');
          if (t) t.receiver.track = this.audio.track;
          this.dispatch('track', { track: this.audio.track, streams: [], receiver: t?.receiver, transceiver: t });
        }
        this.audio.rtp(r);
      }
    }
    async getStats() {
      const m = new W.Map(), now = performance.now();
      const v = this.video;
      if (v) m.set('IT01V', { id: 'IT01V', type: 'inbound-rtp', kind: 'video', timestamp: now, framesDecoded: v.frames, framesReceived: v.frames,
        bytesReceived: v.bytes, packetsReceived: this.stats.packets, packetsLost: 0, frameWidth: v.width, frameHeight: v.height, jitter: 0 });
      if (this.selected) m.set('CP01', { id: 'CP01', type: 'candidate-pair', state: 'succeeded', nominated: true, timestamp: now,
        currentRoundTripTime: 0.001, bytesReceived: this.stats.bytes, localCandidateId: 'L1', remoteCandidateId: 'R1' });
      return m;
    }
    _fail() { if (!this.closed) { this._setIce('disconnected'); this._setConn('failed'); } }
    close() {
      if (this.closed) return;
      this.closed = true;
      this.connectionState = 'closed'; this.iceConnectionState = 'closed'; this.signalingState = 'closed';
      this.udp?.close(); this.video?.close(); this.audio?.close(); this.template.close();
      for (const dc of this.channels) dc.close();
    }
    restartIce() {}
    static generateCertificate() { return Promise.reject(new Error('not supported')); }
  }
  W.RTCPeerConnection = PeerConnection;
  W.webkitRTCPeerConnection = PeerConnection;
}
