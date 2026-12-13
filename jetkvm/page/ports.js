// Access to QEMU's wasm ports (util/wasm-port.c): byte and frame rings in
// the wasm memory, shared with the QEMU threads.
export class WasmPorts {
  constructor(Module) {
    this.M = Module;
    this.table = Number(Module._qemu_wasm_port_table());
    this.ports = new Map();
  }
  get u8() { return this.M.HEAPU8; }
  get i32() {
    if (!this._i32 || this._i32.buffer !== this.M.HEAPU8.buffer)
      this._i32 = new Int32Array(this.M.HEAPU8.buffer);
    return this._i32;
  }
  // look for new ports; returns the map name -> Port
  refresh() {
    const i32 = this.i32, base = this.table >> 2;
    if ((Atomics.load(i32, base) >>> 0) !== 0x31505751) return this.ports;
    const count = Atomics.load(i32, base + 1);
    for (let i = 0; i < count; i++) {
      const d = this.table + 8 + i * 48;
      const raw = this.u8.subarray(d, d + 32);
      const end = raw.indexOf(0);
      const name = new TextDecoder().decode(raw.slice(0, end < 0 ? 32 : end));
      if (!name || this.ports.has(name)) continue;
      const w = (d + 32) >> 2;
      this.ports.set(name, new Port(this, name, i32[w] !== 0,
                                    i32[w + 1] >>> 0, i32[w + 2] >>> 0));
    }
    return this.ports;
  }
}

class Port {
  constructor(ports, name, framed, toPage, fromPage) {
    Object.assign(this, { ports, name, framed, out: fromPage, inp: toPage });
  }
  // read what QEMU wrote: a Uint8Array (bytes) or an array of frames
  read() {
    const i32 = this.ports.i32, u8 = this.ports.u8, r = this.inp;
    const size = i32[r >> 2] >>> 0, mask = size - 1, data = r + 16;
    const head = Atomics.load(i32, (r >> 2) + 1) >>> 0;
    let tail = Atomics.load(i32, (r >> 2) + 2) >>> 0;
    const used = (head - tail) >>> 0;
    if (!used) return this.framed ? [] : null;
    const copy = (off, len) => {
      const out = new Uint8Array(len);
      const pos = (tail + off) & mask, first = Math.min(len, size - pos);
      out.set(u8.subarray(data + pos, data + pos + first), 0);
      if (len > first) out.set(u8.subarray(data, data + len - first), first);
      return out;
    };
    if (!this.framed) {
      const out = copy(0, used);
      Atomics.store(i32, (r >> 2) + 2, (tail + used) | 0);
      return out;
    }
    const frames = [];
    let avail = used;
    while (avail >= 4) {
      const h = copy(0, 4);
      const len = h[0] | h[1] << 8 | h[2] << 16 | h[3] << 24;
      if (avail < 4 + len) break;
      frames.push(copy(4, len));
      tail = (tail + 4 + len) >>> 0;
      avail -= 4 + len;
    }
    Atomics.store(i32, (r >> 2) + 2, tail | 0);
    return frames;
  }
  // write bytes (or one frame); returns false if it does not fit
  write(buf) {
    const i32 = this.ports.i32, u8 = this.ports.u8, r = this.out;
    const size = i32[r >> 2] >>> 0, mask = size - 1, data = r + 16;
    let head = Atomics.load(i32, (r >> 2) + 1) >>> 0;
    const tail = Atomics.load(i32, (r >> 2) + 2) >>> 0;
    const need = buf.length + (this.framed ? 4 : 0);
    if (size - ((head - tail) >>> 0) < need) return false;
    const put = (b) => {
      const pos = head & mask, first = Math.min(b.length, size - pos);
      u8.set(b.subarray(0, first), data + pos);
      if (b.length > first) u8.set(b.subarray(first), data);
      head = (head + b.length) >>> 0;
    };
    if (this.framed) {
      const n = buf.length;
      put(new Uint8Array([n & 255, n >> 8 & 255, n >> 16 & 255, n >>> 24]));
    }
    put(buf);
    Atomics.store(i32, (r >> 2) + 1, head | 0);
    return true;
  }
}
