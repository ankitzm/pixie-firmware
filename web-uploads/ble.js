// Web Bluetooth transport implementing the Firefly Serial Protocol (FSP).
//
// Mirrors components/firefly-hollows/src/task-ble.c. The wire format:
//
//   A "message" = [ 32-byte SHA256(cbor) ][ cbor ]
//   It is sent in chunks over the Content characteristic (0xABF1) as:
//     CMD_START_MESSAGE    0x06  msgLenHi msgLenLo  <payload...>   (offset 0)
//     CMD_CONTINUE_MESSAGE 0x07  offsetHi offsetLo  <payload...>   (offset n)
//   payload per chunk <= 506 bytes (so a write fits in the 512-MTU minus header).
//
//   The device replies the SAME way (indications on 0xABF1): chunked
//   [hash][cbor]. It also emits bare command responses (e.g. STATUS_OK).
//
// The CBOR request envelope the device expects: { v:1, id, method, params }.
// The device validates: id in 1..0x7fffffff, method string, params map/array.

import { encode, decode } from './cbor.js';

const SVC_FSP    = 0xabf0;
const CHR_CONTENT = 0xabf1;
const CHR_LOGGER  = 0xabf2;

const CMD_RESET            = 0x02;
const CMD_QUERY            = 0x03;
const CMD_START_MESSAGE    = 0x06;
const CMD_CONTINUE_MESSAGE = 0x07;

const STATUS_OK = 0x00;

const MAX_CHUNK_PAYLOAD = 506;

async function sha256(bytes) {
  const digest = await crypto.subtle.digest('SHA-256', bytes);
  return new Uint8Array(digest);
}

export class FspConnection {
  constructor() {
    this.device = null;
    this.content = null;
    this.logger = null;
    this._nextId = 1;
    this._pending = null;       // { resolve, reject, id }
    this._rx = null;            // reassembly: { buf, length, offset }
    this.onLog = null;          // optional callback(string)
  }

  get connected() {
    return this.device && this.device.gatt && this.device.gatt.connected;
  }

  async connect() {
    this.device = await navigator.bluetooth.requestDevice({
      filters: [{ services: [SVC_FSP] }],
      optionalServices: [SVC_FSP],
    });

    this.device.addEventListener('gattserverdisconnected', () => {
      this.content = null;
      const p = this._settle();
      if (p) { p.reject(new Error('disconnected')); }
    });

    const server = await this.device.gatt.connect();
    const svc = await server.getPrimaryService(SVC_FSP);

    this.content = await svc.getCharacteristic(CHR_CONTENT);
    await this.content.startNotifications();
    this.content.addEventListener('characteristicvaluechanged',
      (e) => this._onContent(new Uint8Array(e.target.value.buffer)));

    // The logger characteristic is optional; subscribe if present.
    try {
      this.logger = await svc.getCharacteristic(CHR_LOGGER);
      await this.logger.startNotifications();
      this.logger.addEventListener('characteristicvaluechanged', (e) => {
        const text = new TextDecoder().decode(e.target.value.buffer);
        if (this.onLog) { this.onLog(text); }
      });
    } catch (_) { /* no logger */ }

    return this.device.name || '(unnamed)';
  }

  async disconnect() {
    if (this.device && this.device.gatt && this.device.gatt.connected) {
      this.device.gatt.disconnect();
    }
  }

  // Handle an incoming indication on the Content characteristic. These are
  // either bare command responses or chunks of a reply message.
  _onContent(data) {
    if (data.length === 0) { return; }
    const cmd = data[0];

    if (cmd === CMD_START_MESSAGE) {
      const length = (data[1] << 8) | data[2];
      this._rx = { buf: new Uint8Array(length), length, offset: 0 };
      const payload = data.subarray(3);
      this._rx.buf.set(payload, 0);
      this._rx.offset = payload.length;
      this._maybeComplete();
      return;
    }

    if (cmd === CMD_CONTINUE_MESSAGE) {
      if (!this._rx) { return; }
      const offset = (data[1] << 8) | data[2];
      const payload = data.subarray(3);
      this._rx.buf.set(payload, offset);
      this._rx.offset = offset + payload.length;
      this._maybeComplete();
      return;
    }

    // Bare command response (STATUS_OK / error / query reply). The device
    // sends CMD_RESET before a reply message; we just ignore acks here and
    // wait for the message body. Surface non-OK errors if no message follows.
  }

  _settle() {                       // take the pending request, clearing its timer
    const p = this._pending;
    this._pending = null;
    if (p && p.timer) { clearTimeout(p.timer); }
    return p;
  }

  _maybeComplete() {
    if (!this._rx || this._rx.offset < this._rx.length) { return; }

    const full = this._rx.buf;
    this._rx = null;

    // [32-byte hash][cbor] — skip the hash, decode the body.
    const cbor = full.subarray(32);
    let reply;
    try {
      reply = decode(cbor);
    } catch (err) {
      const p = this._settle(); if (p) { p.reject(err); }
      return;
    }

    const p = this._settle();
    if (p) {
      if (reply && reply.error) {
        const e = new Error(reply.error.message || 'device error');
        e.code = reply.error.code;
        p.reject(e);
      } else {
        p.resolve(reply.result !== undefined ? reply.result : reply);
      }
    }
  }

  // Send a single FSP RPC and await the device's reply. One message in
  // flight at a time (the device enforces this; so do we).
  async call(method, params, timeoutMs = 20000) {
    if (!this.content) { throw new Error('not connected'); }
    if (this._pending) { throw new Error('a request is already in flight'); }

    const id = this._nextId++;
    if (this._nextId > 0x7fffffff) { this._nextId = 1; }

    const cbor = encode({ v: 1, id, method, params: params || {} });
    const hash = await sha256(cbor);

    const message = new Uint8Array(32 + cbor.length);
    message.set(hash, 0);
    message.set(cbor, 32);

    const replyPromise = new Promise((resolve, reject) => {
      this._pending = { resolve, reject, id };
    });
    this._pending.timer = setTimeout(() => {
      const p = this._settle();
      if (p) {
        this._rx = null;
        p.reject(new Error(`timed out after ${timeoutMs / 1000}s waiting for '${method}' reply`));
      }
    }, timeoutMs);

    // Chunk and write. First chunk = START with total length; rest = CONTINUE
    // with running offset. offset counts bytes of `message` already sent.
    let offset = 0;
    while (offset < message.length) {
      const remaining = message.length - offset;
      const take = Math.min(remaining, MAX_CHUNK_PAYLOAD);
      const chunk = new Uint8Array(3 + take);
      if (offset === 0) {
        chunk[0] = CMD_START_MESSAGE;
        chunk[1] = (message.length >> 8) & 0xff;
        chunk[2] = message.length & 0xff;
      } else {
        chunk[0] = CMD_CONTINUE_MESSAGE;
        chunk[1] = (offset >> 8) & 0xff;
        chunk[2] = offset & 0xff;
      }
      chunk.set(message.subarray(offset, offset + take), 3);
      await this.content.writeValueWithResponse(chunk);
      offset += take;
    }

    return replyPromise;
  }
}
