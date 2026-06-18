// Web Serial transport for the Firefly Pixie — same Firefly Serial Protocol
// (FSP) as ble.js, over USB-Serial-JTAG instead of BLE. Exposes the identical
// interface (connect / connected / call / onLog) so the Uploader is unchanged.
//
// USB is a raw byte stream with no packet boundaries, so each FSP packet (the
// same <=512-byte CMD_START/CONTINUE chunks BLE sends as GATT writes) is framed
// with a 2-byte big-endian length prefix: [lenHi][lenLo][packet...]. The device
// (taskUsbFunc) frames replies the same way.
//
// Requires Chrome/Edge desktop (Web Serial). The C3's USB-Serial-JTAG shows up
// as a serial port; baud rate is ignored but the API needs a value.

import { encode, decode } from './cbor.js';

const CMD_START_MESSAGE    = 0x06;
const CMD_CONTINUE_MESSAGE = 0x07;
const CMD_LOG              = 0x08;   // device log line (framed by the firmware)
const MAX_CHUNK_PAYLOAD     = 506;   // packet = 3 header + 506 = 509 <= 512

async function sha256(bytes) {
  const d = await crypto.subtle.digest('SHA-256', bytes);
  return new Uint8Array(d);
}

export class SerialConnection {
  constructor() {
    this.port = null;
    this.writer = null;
    this.reader = null;
    this._nextId = 1;
    this._pending = null;       // { resolve, reject }
    this._rx = null;            // message reassembly { buf, length, offset }
    this._frame = new Uint8Array(0); // byte-stream deframing accumulator
    this._open = false;
    this.onLog = null;
  }

  get connected() { return this._open; }

  async connect() {
    if (!navigator.serial) {
      throw new Error('Web Serial not supported (use Chrome/Edge desktop)');
    }
    this.port = await navigator.serial.requestPort();
    await this.port.open({ baudRate: 115200 });
    this._open = true;
    this.writer = this.port.writable.getWriter();
    this._readLoop();   // background
    const info = this.port.getInfo ? this.port.getInfo() : {};
    return info.usbProductId ? `USB ${info.usbVendorId}:${info.usbProductId}` : 'USB';
  }

  async disconnect() {
    this._open = false;
    try { if (this.reader) { await this.reader.cancel(); } } catch (_) {}
    try { if (this.writer) { this.writer.releaseLock(); } } catch (_) {}
    try { if (this.port) { await this.port.close(); } } catch (_) {}
  }

  async _readLoop() {
    try {
      this.reader = this.port.readable.getReader();
      while (this._open) {
        const { value, done } = await this.reader.read();
        if (done) { break; }
        if (value && value.length) { this._onBytes(value); }
      }
    } catch (err) {
      const p = this._settle();
      if (p) { p.reject(new Error('serial read: ' + err.message)); }
    } finally {
      this._open = false;
    }
  }

  // Accumulate the byte stream and extract [len][packet] frames.
  _onBytes(chunk) {
    const merged = new Uint8Array(this._frame.length + chunk.length);
    merged.set(this._frame, 0);
    merged.set(chunk, this._frame.length);
    this._frame = merged;

    let off = 0;
    while (this._frame.length - off >= 2) {
      const len = (this._frame[off] << 8) | this._frame[off + 1];
      if (len === 0 || len > 520) {        // desync guard
        off = this._frame.length;          // drop the buffer
        break;
      }
      if (this._frame.length - off < 2 + len) { break; }   // wait for the rest
      this._onPacket(this._frame.subarray(off + 2, off + 2 + len));
      off += 2 + len;
    }
    this._frame = this._frame.slice(off);
  }

  // One FSP packet (same handling as ble.js _onContent).
  _onPacket(data) {
    if (data.length === 0) { return; }
    const cmd = data[0];

    if (cmd === CMD_START_MESSAGE) {
      const length = (data[1] << 8) | data[2];
      this._rx = { buf: new Uint8Array(length), length, offset: 0 };
      const payload = data.subarray(3);
      this._rx.buf.set(payload, 0);
      this._rx.offset = payload.length;
      this._maybeComplete();
    } else if (cmd === CMD_CONTINUE_MESSAGE) {
      if (!this._rx) { return; }
      const offset = (data[1] << 8) | data[2];
      const payload = data.subarray(3);
      this._rx.buf.set(payload, offset);
      this._rx.offset = offset + payload.length;
      this._maybeComplete();
    } else if (cmd === CMD_LOG) {
      // Device log line forwarded from the firmware (FFX_LOG over USB).
      if (this.onLog) {
        try { this.onLog(new TextDecoder().decode(data.subarray(1))); } catch (_) {}
      }
    }
    // other bare command bytes (e.g. CMD_RESET) are ignored
  }

  _settle() {                       // take the pending request, clearing its timer
    const p = this._pending;
    this._pending = null;
    if (p && p.timer) { clearTimeout(p.timer); }
    return p;
  }

  _maybeComplete() {
    if (!this._rx || this._rx.offset < this._rx.length) { return; }
    const full = this._rx.buf; this._rx = null;
    let reply;
    try { reply = decode(full.subarray(32)); }   // skip 32-byte hash
    catch (err) {
      const p = this._settle(); if (p) { p.reject(err); }
      return;
    }
    const p = this._settle();
    if (p) {
      if (this.onLog && this._sentAt) {
        const replyMs = Math.round(performance.now() - this._sentAt);
        this.onLog(`[t] write ${this._writeMs}ms  reply ${replyMs}ms`);
      }
      if (reply && reply.error) {
        const e = new Error(reply.error.message || 'device error');
        e.code = reply.error.code; p.reject(e);
      } else {
        p.resolve(reply.result !== undefined ? reply.result : reply);
      }
    }
  }

  async _writePacket(packet) {
    const framed = new Uint8Array(2 + packet.length);
    framed[0] = (packet.length >> 8) & 0xff;
    framed[1] = packet.length & 0xff;
    framed.set(packet, 2);
    await this.writer.write(framed);
  }

  // Same as FspConnection.call: one message in flight, await the reply.
  // `timeoutMs` rejects a stalled call with a clear error instead of hanging.
  async call(method, params, timeoutMs = 20000) {
    if (!this._open) { throw new Error('not connected'); }
    if (this._pending) { throw new Error('a request is already in flight'); }

    const id = this._nextId++;
    if (this._nextId > 0x7fffffff) { this._nextId = 1; }

    const cbor = encode({ v: 1, id, method, params: params || {} });
    const hash = await sha256(cbor);
    const message = new Uint8Array(32 + cbor.length);
    message.set(hash, 0);
    message.set(cbor, 32);

    const replyPromise = new Promise((resolve, reject) => {
      this._pending = { resolve, reject };
    });
    this._pending.timer = setTimeout(() => {
      const p = this._settle();
      if (p) {
        this._rx = null;   // drop any partial reassembly
        p.reject(new Error(`timed out after ${timeoutMs / 1000}s waiting for '${method}' reply`));
      }
    }, timeoutMs);

    // Build the ENTIRE framed byte stream ([lenHi][lenLo][packet])* and send it
    // in ONE writer.write(). Awaiting ~30 tiny writes per 15KB chunk is what made
    // the upload ~5KB/s -- Web Serial has high per-write latency. The device
    // deframes the byte stream identically no matter how it's split into writes.
    const nPkts = Math.ceil(message.length / MAX_CHUNK_PAYLOAD);
    const wire = new Uint8Array(message.length + nPkts * 5);  // 5 = len(2)+hdr(3)
    let w = 0, offset = 0;
    while (offset < message.length) {
      const take = Math.min(message.length - offset, MAX_CHUNK_PAYLOAD);
      const plen = 3 + take;
      wire[w++] = (plen >> 8) & 0xff;     // frame length
      wire[w++] = plen & 0xff;
      if (offset === 0) {
        wire[w++] = CMD_START_MESSAGE;
        wire[w++] = (message.length >> 8) & 0xff;
        wire[w++] = message.length & 0xff;
      } else {
        wire[w++] = CMD_CONTINUE_MESSAGE;
        wire[w++] = (offset >> 8) & 0xff;
        wire[w++] = offset & 0xff;
      }
      wire.set(message.subarray(offset, offset + take), w);
      w += take;
      offset += take;
    }
    const tw = performance.now();
    await this.writer.write(wire.subarray(0, w));
    this._writeMs = Math.round(performance.now() - tw);   // time to push bytes out
    this._sentAt = performance.now();                     // for reply-latency split

    return replyPromise;
  }
}
