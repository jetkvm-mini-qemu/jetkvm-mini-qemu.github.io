// A small TCP/IP stack in the page: the "host" side of the emulated
// device's Ethernet, like QEMU's user networking (slirp) does natively.
//
//   10.0.2.2   this page (gateway, DHCP server; HTTP client to the device)
//   10.0.2.3   DNS (answers "no such name": the device has no internet)
//   10.0.2.15  the device (DHCP lease)
//
// It answers ARP for every address, refuses TCP connections the device
// opens (RST), and gives the page TCP client connections to the device
// (HTTP, WebSocket) and UDP sockets (WebRTC).

const HOST_MAC = [0x52, 0x55, 0x0a, 0x00, 0x02, 0x02];
const ip4 = (s) => s.split('.').map(Number);
export const HOST_IP = '10.0.2.2', DNS_IP = '10.0.2.3', GUEST_IP = '10.0.2.15';
const ipStr = (b, o) => `${b[o]}.${b[o + 1]}.${b[o + 2]}.${b[o + 3]}`;
const be16 = (b, o) => b[o] << 8 | b[o + 1];
const be32 = (b, o) => (b[o] << 24 | b[o + 1] << 16 | b[o + 2] << 8 | b[o + 3]) >>> 0;
const put16 = (b, o, v) => { b[o] = v >> 8 & 255; b[o + 1] = v & 255; };
const put32 = (b, o, v) => { b[o] = v >>> 24; b[o + 1] = v >> 16 & 255; b[o + 2] = v >> 8 & 255; b[o + 3] = v & 255; };
const seqLt = (a, b) => ((a - b) | 0) < 0;

function csum(buf, off, len, init = 0) {
  let s = init;
  for (let i = 0; i + 1 < len; i += 2) s += buf[off + i] << 8 | buf[off + i + 1];
  if (len & 1) s += buf[off + len - 1] << 8;
  while (s > 0xffff) s = (s & 0xffff) + (s >>> 16);
  return s;
}
const fold = (s) => (~s) & 0xffff;

export class NetStack {
  constructor(sendFrame, log = () => {}) {
    this.sendFrame = sendFrame;
    this.log = log;
    this.guestMac = null;
    this.ipId = 1;
    this.tcp = new Map();           // "lport:rport" -> TcpConn
    this.udp = new Map();           // local port -> handler(data, ip, port)
    this.nextPort = 40000;
    this.onLease = null; this.onRestart = null;
    // The device's cookies (its login session). The UI's requests reach the
    // device through a service worker, and a browser neither shows a service
    // worker the Cookie header nor stores a Set-Cookie it answers with: the
    // page keeps them, as the browser would for the device's own origin.
    this.cookies = new Map();
    this.leased = false;
  }

  // --- link layer -------------------------------------------------------
  input(f) {
    if (f.length < 14) return;
    const type = be16(f, 12);
    if (type === 0x0806) this.arp(f);
    else if (type === 0x0800) this.ipv4(f);
  }
  eth(dstMac, type, payload) {
    const f = new Uint8Array(14 + payload.length);
    f.set(dstMac || [255, 255, 255, 255, 255, 255], 0);
    f.set(HOST_MAC, 6);
    put16(f, 12, type);
    f.set(payload, 14);
    this.sendFrame(f);
  }
  arp(f) {
    const p = f.subarray(14);
    if (be16(p, 6) !== 1) return;                 // requests only
    this.guestMac = Array.from(p.subarray(8, 14));
    const target = p.subarray(24, 28);
    if (ipStr(target, 0) === GUEST_IP) return;     // gratuitous / probe
    const r = new Uint8Array(28);
    r.set(p.subarray(0, 6), 0);
    put16(r, 6, 2);
    r.set(HOST_MAC, 8); r.set(target, 14);
    r.set(p.subarray(8, 14), 18); r.set(p.subarray(14, 18), 24);
    this.eth(this.guestMac, 0x0806, r);
  }

  // --- IPv4 -------------------------------------------------------------
  ipv4(f) {
    const p = f.subarray(14);
    const ihl = (p[0] & 15) * 4, total = be16(p, 2), proto = p[9];
    if (total > p.length || (be16(p, 6) & 0x3fff)) return;   // no fragments
    this.guestMac = Array.from(f.subarray(6, 12));
    const src = ipStr(p, 12), dst = ipStr(p, 16), body = p.subarray(ihl, total);
    if (proto === 17) this.udpIn(src, dst, body);
    else if (proto === 6) this.tcpIn(src, dst, body);
    else if (proto === 1 && body[0] === 8) {                  // ping
      const r = body.slice(); r[0] = 0; put16(r, 2, 0); put16(r, 2, fold(csum(r, 0, r.length)));
      this.ipOut(dst, src, 1, r);
    }
  }
  ipOut(src, dst, proto, body) {
    const p = new Uint8Array(20 + body.length);
    p[0] = 0x45; put16(p, 2, p.length); put16(p, 4, this.ipId++ & 0xffff);
    put16(p, 6, 0x4000); p[8] = 64; p[9] = proto;
    p.set(ip4(src), 12); p.set(ip4(dst), 16);
    put16(p, 10, fold(csum(p, 0, 20)));
    p.set(body, 20);
    const bcast = dst === '255.255.255.255';
    this.eth(bcast ? null : this.guestMac, 0x0800, p);
  }
  pseudo(src, dst, proto, len) {
    const s = ip4(src), d = ip4(dst);
    return (s[0] << 8 | s[1]) + (s[2] << 8 | s[3]) + (d[0] << 8 | d[1]) + (d[2] << 8 | d[3]) + proto + len;
  }

  // --- UDP --------------------------------------------------------------
  udpIn(src, dst, u) {
    const sport = be16(u, 0), dport = be16(u, 2), data = u.subarray(8, be16(u, 4));
    if (dport === 67) return this.dhcp(data);
    if (dport === 53) return this.dns(src, sport, dst, data);
    const h = this.udp.get(dport);
    if (h) h(data, src, sport);
  }
  udpOut(src, sport, dst, dport, data) {
    const u = new Uint8Array(8 + data.length);
    put16(u, 0, sport); put16(u, 2, dport); put16(u, 4, u.length); u.set(data, 8);
    put16(u, 6, fold(csum(u, 0, u.length, this.pseudo(src, dst, 17, u.length))) || 0xffff);
    this.ipOut(src, dst, 17, u);
  }
  udpBind(handler, port = 0) {
    port = port || this.nextPort++;
    this.udp.set(port, handler);
    return { port, send: (data, ip, rport) => this.udpOut(HOST_IP, port, ip, rport, data),
             close: () => this.udp.delete(port) };
  }

  dhcp(d) {
    if (d[0] !== 1 || be32(d, 236) !== 0x63825363) return;
    let type = 0;
    for (let i = 240; i < d.length && d[i] !== 255;) {
      if (d[i] === 0) { i++; continue; }
      if (d[i] === 53) type = d[i + 2];
      i += 2 + d[i + 1];
    }
    const reply = type === 1 ? 2 : type === 3 ? 5 : 0;      // OFFER / ACK
    if (!reply) return;
    if (type === 1 && this.leased) {
      // a DISCOVER after the lease: the device restarted. Its connections
      // are gone, and a request waiting for its answer would wait forever.
      this.leased = false;
      this.log('DHCP: the device restarted');
      for (const c of [...this.tcp.values()]) c.abort('device restarted');
      this.onRestart?.();
    }
    const r = new Uint8Array(300);
    r[0] = 2; r[1] = 1; r[2] = 6;
    r.set(d.subarray(4, 8), 4);                               // xid
    r.set(ip4(GUEST_IP), 16); r.set(ip4(HOST_IP), 20);
    r.set(d.subarray(28, 44), 28);                            // chaddr
    put32(r, 236, 0x63825363);
    let o = 240;
    const opt = (code, bytes) => { r[o++] = code; r[o++] = bytes.length; r.set(bytes, o); o += bytes.length; };
    opt(53, [reply]); opt(54, ip4(HOST_IP)); opt(51, [0, 1, 0x51, 0x80]);
    opt(1, [255, 255, 255, 0]); opt(3, ip4(HOST_IP)); opt(6, ip4(DNS_IP));
    r[o++] = 255;
    this.guestMac = Array.from(d.subarray(28, 34));
    this.udpOut(HOST_IP, 67, '255.255.255.255', 68, r.subarray(0, Math.max(o, 300)));
    if (reply === 5 && !this.leased) { this.leased = true; this.log('DHCP: lease 10.0.2.15'); this.onLease?.(); }
  }
  dns(src, sport, dst, q) {
    if (q.length < 12) return;
    const r = q.slice();
    r[2] = 0x81 | (q[2] & 1); r[3] = 0x83;                    // response, NXDOMAIN
    put16(r, 6, 0); put16(r, 8, 0); put16(r, 10, 0);
    this.udpOut(dst, 53, src, sport, r);
  }

  // --- TCP --------------------------------------------------------------
  tcpIn(src, dst, t) {
    const sport = be16(t, 0), dport = be16(t, 2);
    const c = this.tcp.get(`${dport}:${sport}`);
    if (c && src === GUEST_IP) return c.input(t);
    const flags = t[13];
    if (flags & 4) return;                                    // RST: ignore
    // nobody listens on the page side: refuse
    const seq = be32(t, 4), ack = be32(t, 8);
    const len = t.length - (t[12] >> 4) * 4 + (flags & 2 ? 1 : 0) + (flags & 1 ? 1 : 0);
    if (flags & 16) this.tcpOut(dst, dport, src, sport, ack, 0, 4, null);
    else this.tcpOut(dst, dport, src, sport, 0, (seq + len) >>> 0, 0x14, null);
  }
  tcpOut(src, sport, dst, dport, seq, ack, flags, data, win = 65535, mss = 0) {
    const hl = mss ? 24 : 20, n = data ? data.length : 0;
    const t = new Uint8Array(hl + n);
    put16(t, 0, sport); put16(t, 2, dport); put32(t, 4, seq); put32(t, 8, ack);
    t[12] = (hl / 4) << 4; t[13] = flags; put16(t, 14, win);
    if (mss) { t[20] = 2; t[21] = 4; put16(t, 22, mss); }
    if (n) t.set(data, hl);
    put16(t, 16, fold(csum(t, 0, t.length, this.pseudo(src, dst, 6, t.length))));
    this.ipOut(src, dst, 6, t);
  }
  // open a connection to the device; resolves when established
  connect(port) {
    const lport = this.nextPort++;
    if (this.nextPort > 60000) this.nextPort = 40000;
    const c = new TcpConn(this, lport, port);
    this.tcp.set(`${lport}:${port}`, c);
    return c.open();
  }
}

export class TcpConn {
  constructor(stack, lport, rport) {
    Object.assign(this, { stack, lport, rport });
    this.iss = (Math.random() * 0xffffffff) >>> 0;
    this.sndUna = this.iss; this.sndNxt = this.iss;
    this.rcvNxt = 0; this.peerWnd = 4096; this.mss = 1400;
    this.out = [];             // queued Uint8Arrays not yet acked (from sndUna)
    this.outLen = 0;
    this.state = 'closed';
    this.finQueued = false; this.finSent = false;
    this.ondata = null; this.onclose = null;
  }
  send(flags, seq, data) {
    this.stack.tcpOut(HOST_IP, this.lport, GUEST_IP, this.rport, seq, this.rcvNxt, flags, data,
                      65535, flags & 2 ? 1460 : 0);
  }
  open() {
    this.state = 'syn-sent';
    this.send(2, this.iss, null);
    this.sndNxt = (this.iss + 1) >>> 0;
    this.armTimer();
    return new Promise((res, rej) => { this.resolveOpen = res; this.rejectOpen = rej; });
  }
  armTimer() {
    clearTimeout(this.timer);
    this.timer = setTimeout(() => this.retransmit(), this.state === 'syn-sent' ? 1000 : 400);
  }
  retransmit() {
    if (this.state === 'syn-sent') {
      if ((this.synTries = (this.synTries || 0) + 1) > 20) return this.abort('connect timeout');
      this.send(2, this.iss, null); return this.armTimer();
    }
    if (this.state === 'closed') return;
    this.sndNxt = this.sndUna;          // go back N
    this.finSent = false;
    this.flush();
  }
  input(t) {
    const flags = t[13], seq = be32(t, 4), ack = be32(t, 8);
    const data = t.subarray((t[12] >> 4) * 4);
    this.peerWnd = be16(t, 14);
    if (flags & 4) return this.abort('reset');
    if (this.state === 'syn-sent') {
      if ((flags & 0x12) !== 0x12 || ack !== this.sndNxt) return;
      for (let i = 20; i < (t[12] >> 4) * 4;) {           // MSS option
        if (t[i] === 0) break; if (t[i] === 1) { i++; continue; }
        if (t[i] === 2) this.mss = Math.min(1400, be16(t, i + 2));
        i += t[i + 1] || 1;
      }
      this.rcvNxt = (seq + 1) >>> 0; this.sndUna = ack;
      this.state = 'open';
      clearTimeout(this.timer);
      this.send(16, this.sndNxt, null);
      this.resolveOpen(this);
      return this.flush();
    }
    if (flags & 16) {
      const acked = (ack - this.sndUna) | 0;
      if (acked > 0 && !seqLt(this.sndNxt, ack)) {
        let n = acked;
        if (this.finSent && ack === this.sndNxt) n--;      // FIN takes one
        while (n > 0 && this.out.length) {
          const b = this.out[0];
          if (b.length <= n) { this.out.shift(); n -= b.length; this.outLen -= b.length; }
          else { this.out[0] = b.subarray(n); this.outLen -= n; n = 0; }
        }
        this.sndUna = ack;
        if (this.sndUna === this.sndNxt) clearTimeout(this.timer); else this.armTimer();
        if (this.finSent && this.sndUna === this.sndNxt && this.state === 'peer-closed') this.finish();
      }
    }
    let ackNeeded = false;
    if (data.length) {
      if (seq === this.rcvNxt) {
        this.rcvNxt = (this.rcvNxt + data.length) >>> 0;
        this.ondata?.(data.slice());
      }
      ackNeeded = true;
    }
    if ((flags & 1) && ((seq + data.length) >>> 0) === this.rcvNxt) {
      this.rcvNxt = (this.rcvNxt + 1) >>> 0;
      ackNeeded = true;
      if (this.state === 'open') { this.state = 'peer-closed'; this.onend?.(); }
      if (this.finSent && this.sndUna === this.sndNxt) this.finish();
    }
    if (ackNeeded) this.send(16, this.sndNxt, null);
    this.flush();
  }
  write(data) {
    if (this.state === 'closed') return;
    if (data.length) { this.out.push(data); this.outLen += data.length; }
    this.flush();
  }
  flush() {
    if (this.state !== 'open' && this.state !== 'peer-closed') return;
    const win = Math.max(this.peerWnd, 1);
    let sent = (this.sndNxt - this.sndUna) >>> 0;
    if (this.finSent) sent--;
    while (sent < this.outLen && sent < win) {
      const len = Math.min(this.mss, this.outLen - sent, win - sent);
      const seg = this.slice(sent, len);
      this.send(0x18, this.sndNxt, seg);
      this.sndNxt = (this.sndNxt + len) >>> 0;
      sent += len;
    }
    if (this.finQueued && !this.finSent && sent >= this.outLen) {
      this.send(0x11, this.sndNxt, null);
      this.sndNxt = (this.sndNxt + 1) >>> 0;
      this.finSent = true;
    }
    if (this.sndNxt !== this.sndUna) this.armTimer();
  }
  slice(off, len) {
    const r = new Uint8Array(len);
    let o = 0;
    for (const b of this.out) {
      if (off >= b.length) { off -= b.length; continue; }
      const take = Math.min(b.length - off, len - o);
      r.set(b.subarray(off, off + take), o); o += take; off = 0;
      if (o === len) break;
    }
    return r;
  }
  close() { this.finQueued = true; this.flush(); }
  abort(why) {
    clearTimeout(this.timer);
    if (this.state === 'syn-sent') this.rejectOpen?.(new Error(why));
    if (this.state !== 'closed' && why !== 'reset') this.send(4, this.sndNxt, null);
    this.finish(why);
  }
  finish(why) {
    clearTimeout(this.timer);
    if (this.state === 'closed') return;
    this.state = 'closed';
    this.stack.tcp.delete(`${this.lport}:${this.rport}`);
    this.onclose?.(why);
  }
}

// --- HTTP/1.1 over a TcpConn ------------------------------------------------
const enc = new TextEncoder(), dec = new TextDecoder();
function concat(chunks) {
  let n = 0; for (const c of chunks) n += c.length;
  const r = new Uint8Array(n); let o = 0;
  for (const c of chunks) { r.set(c, o); o += c.length; }
  return r;
}

// Send a request to the device; resolves {status, statusText, headers
// (array of [name, value]), body (Uint8Array)} when the response is complete.
// the Cookie header for the device, from what it has set
export function cookieHeader(stack) {
  return [...stack.cookies].map(([k, v]) => `${k}=${v}`).join('; ');
}
// keep the cookies of a response's Set-Cookie headers (Max-Age=0 or an
// expiry in the past deletes one)
export function keepCookies(stack, headers) {
  for (const [k, v] of headers) {
    if (!/^set-cookie$/i.test(k)) continue;
    const [pair, ...attrs] = v.split(';');
    const i = pair.indexOf('=');
    if (i <= 0) continue;
    const name = pair.slice(0, i).trim(), value = pair.slice(i + 1).trim();
    const gone = attrs.some((a) => {
      const [an, av = ''] = a.split('=').map((x) => x.trim());
      return (/^max-age$/i.test(an) && +av <= 0) || (/^expires$/i.test(an) && Date.parse(av) < Date.now());
    });
    if (gone || value === '') stack.cookies.delete(name); else stack.cookies.set(name, value);
  }
}

export async function httpRequest(stack, { method = 'GET', path = '/', headers = [], body = null }, port = 80) {
  const c = await stack.connect(port);
  let head = `${method} ${path} HTTP/1.1\r\n`;
  const hs = headers.filter(([k]) => !/^(host|connection|content-length|transfer-encoding|accept-encoding|cookie)$/i.test(k));
  hs.push(['Host', GUEST_IP], ['Connection', 'close'], ['Accept-Encoding', 'identity']);
  if (stack.cookies.size) hs.push(['Cookie', cookieHeader(stack)]);
  if (body && body.length) hs.push(['Content-Length', String(body.length)]);
  for (const [k, v] of hs) head += `${k}: ${v}\r\n`;
  c.write(concat([enc.encode(head + '\r\n'), body || new Uint8Array(0)]));
  return new Promise((resolve, reject) => {
    // Joining the chunks for every segment would copy the response over and
    // over (the UI's files are up to hundreds of kB): with a Content-Length,
    // wait until it is all there.
    const chunks = [];
    let res = null, done = false, got = 0, want = 0;
    const tryParse = (final) => {
      if (!final && want && got < want) return;
      const all = concat(chunks);
      if (!res) {
        const end = findSeq(all, [13, 10, 13, 10]);
        if (end < 0) { if (final) fail('bad response'); return; }
        const lines = dec.decode(all.subarray(0, end)).split('\r\n');
        const m = /^HTTP\/1\.\d (\d+) ?(.*)$/.exec(lines[0]);
        if (!m) return fail('bad status line');
        res = { status: +m[1], statusText: m[2], headers: lines.slice(1).map(l => {
          const i = l.indexOf(':'); return [l.slice(0, i).trim(), l.slice(i + 1).trim()]; }), start: end + 4 };
        keepCookies(stack, res.headers);
      }
      const get = (n) => res.headers.find(([k]) => k.toLowerCase() === n)?.[1];
      const data = all.subarray(res.start);
      const cl = get('content-length');
      if (cl !== undefined && !/chunked/i.test(get('transfer-encoding') || '')) want = res.start + +cl;
      if (method === 'HEAD' || res.status === 204 || res.status === 304) return finish(new Uint8Array(0));
      if (/chunked/i.test(get('transfer-encoding') || '')) {
        const b = dechunk(data);
        if (b) return finish(b);
      } else if (cl !== undefined) {
        if (data.length >= +cl) return finish(data.subarray(0, +cl));
      } else if (final) return finish(data);
      if (final) fail('connection closed early');
    };
    const finish = (b) => {
      if (done) return; done = true;
      res.headers = res.headers.filter(([k]) => !/^(transfer-encoding|content-length|connection)$/i.test(k));
      resolve({ status: res.status, statusText: res.statusText, headers: res.headers, body: b.slice() });
      c.close();
    };
    const fail = (why) => { if (!done) { done = true; reject(new Error(why)); c.abort('error'); } };
    c.ondata = (d) => { chunks.push(d); got += d.length; tryParse(false); };
    c.onend = () => tryParse(true);
    c.onclose = (why) => { if (!done) tryParse(true); if (!done) fail(why || 'closed'); };
  });
}
function findSeq(a, s) {
  outer: for (let i = 0; i + s.length <= a.length; i++) {
    for (let j = 0; j < s.length; j++) if (a[i + j] !== s[j]) continue outer;
    return i;
  }
  return -1;
}
function dechunk(d) {
  const out = []; let o = 0;
  for (;;) {
    const e = findSeq(d.subarray(o), [13, 10]);
    if (e < 0) return null;
    const n = parseInt(dec.decode(d.subarray(o, o + e)).split(';')[0], 16);
    o += e + 2;
    if (n === 0) return concat(out);
    if (d.length < o + n + 2) return null;
    out.push(d.subarray(o, o + n)); o += n + 2;
  }
}

// --- WebSocket client over a TcpConn -----------------------------------------
// A WebSocket-like object (onopen/onmessage/onclose/onerror, send, close).
export class TcpWebSocket {
  constructor(stack, path, protocols = []) {
    this.readyState = 0; this.protocol = ''; this.extensions = ''; this.binaryType = 'blob';
    this.bufferedAmount = 0;
    this.listeners = {};
    this.open(stack, path, protocols).catch((e) => this.fail(e));
  }
  addEventListener(t, f) { (this.listeners[t] ||= []).push(f); }
  removeEventListener(t, f) { this.listeners[t] = (this.listeners[t] || []).filter(x => x !== f); }
  emit(t, ev) { this['on' + t]?.(ev); for (const f of this.listeners[t] || []) f(ev); }
  async open(stack, path, protocols) {
    const c = this.c = await stack.connect(80);
    const key = btoa(String.fromCharCode(...crypto.getRandomValues(new Uint8Array(16))));
    let req = `GET ${path} HTTP/1.1\r\nHost: ${GUEST_IP}\r\nOrigin: http://${GUEST_IP}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: ${key}\r\nSec-WebSocket-Version: 13\r\n`;
    if (protocols.length) req += `Sec-WebSocket-Protocol: ${protocols.join(', ')}\r\n`;
    if (stack.cookies.size) req += `Cookie: ${cookieHeader(stack)}\r\n`;
    c.write(enc.encode(req + '\r\n'));
    let buf = new Uint8Array(0), upgraded = false, frag = [], fragOp = 0;
    c.ondata = (d) => {
      buf = concat([buf, d]);
      if (!upgraded) {
        const e = findSeq(buf, [13, 10, 13, 10]);
        if (e < 0) return;
        const head = dec.decode(buf.subarray(0, e));
        if (!/^HTTP\/1\.1 101/.test(head)) return this.fail(new Error('upgrade refused: ' + head.split('\r\n')[0]));
        const p = /sec-websocket-protocol:\s*(.*)/i.exec(head); if (p) this.protocol = p[1].trim();
        upgraded = true; buf = buf.subarray(e + 4);
        this.readyState = 1; this.emit('open', { type: 'open' });
      }
      for (;;) {
        if (buf.length < 2) return;
        let len = buf[1] & 127, o = 2;
        if (len === 126) { if (buf.length < 4) return; len = be16(buf, 2); o = 4; }
        else if (len === 127) { if (buf.length < 10) return; len = be32(buf, 6); o = 10; }
        if (buf.length < o + len) return;
        const op = buf[0] & 15, fin = buf[0] & 128, payload = buf.slice(o, o + len);
        buf = buf.subarray(o + len);
        if (op === 8) { this.sendFrame(8, payload.subarray(0, 2)); return this.closed(payload.length >= 2 ? be16(payload, 0) : 1005); }
        if (op === 9) { this.sendFrame(10, payload); continue; }
        if (op === 10) continue;
        if (op) fragOp = op;
        frag.push(payload);
        if (!fin) continue;
        const msg = concat(frag); frag = [];
        let data;
        if (fragOp === 1) data = dec.decode(msg);
        else data = this.binaryType === 'arraybuffer' ? msg.buffer : new Blob([msg]);
        this.emit('message', { type: 'message', data });
      }
    };
    c.onend = () => this.closed(1006);
    c.onclose = () => this.closed(1006);
  }
  sendFrame(op, payload) {
    if (!this.c) return;
    const n = payload.length, hl = n < 126 ? 2 : n < 65536 ? 4 : 10;
    const f = new Uint8Array(hl + 4 + n);
    f[0] = 0x80 | op;
    if (n < 126) f[1] = 0x80 | n;
    else if (n < 65536) { f[1] = 0x80 | 126; put16(f, 2, n); }
    else { f[1] = 0x80 | 127; put32(f, 6, n); }
    const mask = crypto.getRandomValues(new Uint8Array(4));
    f.set(mask, hl);
    for (let i = 0; i < n; i++) f[hl + 4 + i] = payload[i] ^ mask[i & 3];
    this.c.write(f);
  }
  send(data) {
    if (this.readyState !== 1) throw new Error('WebSocket is not open');
    if (typeof data === 'string') this.sendFrame(1, enc.encode(data));
    else if (data instanceof ArrayBuffer) this.sendFrame(2, new Uint8Array(data));
    else if (ArrayBuffer.isView(data)) this.sendFrame(2, new Uint8Array(data.buffer, data.byteOffset, data.byteLength));
    else if (data instanceof Blob) data.arrayBuffer().then(b => this.sendFrame(2, new Uint8Array(b)));
  }
  close(code = 1000) {
    if (this.readyState >= 2) return;
    this.readyState = 2;
    const p = new Uint8Array(2); put16(p, 0, code);
    this.sendFrame(8, p);
    setTimeout(() => this.closed(code), 1000);
  }
  fail(e) { this.emit('error', { type: 'error', error: e }); this.closed(1006); }
  closed(code) {
    if (this.readyState === 3) return;
    this.readyState = 3;
    this.c?.close();
    this.emit('close', { type: 'close', code, reason: '', wasClean: code !== 1006 });
  }
}
Object.assign(TcpWebSocket, { CONNECTING: 0, OPEN: 1, CLOSING: 2, CLOSED: 3 });
