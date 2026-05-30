// Minimal CBOR encode/decode for the Firefly Serial Protocol (FSP).
//
// Only the subset the device uses is implemented:
//   - unsigned integers (major type 0)
//   - byte strings   (major type 2)
//   - text strings   (major type 3)
//   - arrays         (major type 4)
//   - maps           (major type 5)
//   - false/true/null (major type 7 simple values)
//
// This mirrors components/firefly-ethers/src/cbor.c well enough for the
// {v, id, method, params} request envelope and the device's reply maps.

function encodeHead(major, value, out) {
  const mt = major << 5;
  if (value < 24) {
    out.push(mt | value);
  } else if (value < 0x100) {
    out.push(mt | 24, value);
  } else if (value < 0x10000) {
    out.push(mt | 25, value >> 8, value & 0xff);
  } else if (value < 0x100000000) {
    out.push(mt | 26, (value >>> 24) & 0xff, (value >> 16) & 0xff,
      (value >> 8) & 0xff, value & 0xff);
  } else {
    // 64-bit; split into two 32-bit halves
    const hi = Math.floor(value / 0x100000000);
    const lo = value >>> 0;
    out.push(mt | 27,
      (hi >> 24) & 0xff, (hi >> 16) & 0xff, (hi >> 8) & 0xff, hi & 0xff,
      (lo >> 24) & 0xff, (lo >> 16) & 0xff, (lo >> 8) & 0xff, lo & 0xff);
  }
}

// Encode a JS value to a Uint8Array.
//   numbers          -> uint
//   strings          -> text string
//   Uint8Array       -> byte string
//   arrays           -> array
//   {__map: [[k,v],...]} or plain object -> map (string keys, insertion order)
//   true/false/null  -> simple
export function encode(value) {
  const out = [];
  encodeValue(value, out);
  return Uint8Array.from(out);
}

function encodeValue(value, out) {
  if (value === null) { out.push(0xf6); return; }
  if (value === true) { out.push(0xf5); return; }
  if (value === false) { out.push(0xf4); return; }

  if (typeof value === 'number') {
    if (value < 0 || !Number.isFinite(value)) {
      throw new Error('only unsigned integers supported: ' + value);
    }
    encodeHead(0, value, out);
    return;
  }

  if (typeof value === 'string') {
    const bytes = new TextEncoder().encode(value);
    encodeHead(3, bytes.length, out);
    for (const b of bytes) { out.push(b); }
    return;
  }

  if (value instanceof Uint8Array) {
    encodeHead(2, value.length, out);
    for (const b of value) { out.push(b); }
    return;
  }

  if (Array.isArray(value)) {
    encodeHead(4, value.length, out);
    for (const item of value) { encodeValue(item, out); }
    return;
  }

  if (typeof value === 'object') {
    const keys = Object.keys(value);
    encodeHead(5, keys.length, out);
    for (const k of keys) {
      encodeValue(k, out);          // string key
      encodeValue(value[k], out);   // value
    }
    return;
  }

  throw new Error('unsupported CBOR value: ' + typeof value);
}

// Decode a Uint8Array to a JS value. Returns the decoded value.
export function decode(bytes) {
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const state = { view, bytes, pos: 0 };
  return decodeValue(state);
}

function readHead(state) {
  const ib = state.bytes[state.pos++];
  const major = ib >> 5;
  const info = ib & 0x1f;
  let value;
  if (info < 24) {
    value = info;
  } else if (info === 24) {
    value = state.bytes[state.pos++];
  } else if (info === 25) {
    value = state.view.getUint16(state.pos); state.pos += 2;
  } else if (info === 26) {
    value = state.view.getUint32(state.pos); state.pos += 4;
  } else if (info === 27) {
    const hi = state.view.getUint32(state.pos);
    const lo = state.view.getUint32(state.pos + 4);
    state.pos += 8;
    value = hi * 0x100000000 + lo;
  } else {
    value = info; // simple value (20-23 etc.)
  }
  return { major, info, value };
}

function decodeValue(state) {
  const h = readHead(state);
  switch (h.major) {
    case 0: // uint
      return h.value;
    case 2: { // byte string
      const out = state.bytes.subarray(state.pos, state.pos + h.value);
      state.pos += h.value;
      return new Uint8Array(out);
    }
    case 3: { // text string
      const out = state.bytes.subarray(state.pos, state.pos + h.value);
      state.pos += h.value;
      return new TextDecoder().decode(out);
    }
    case 4: { // array
      const arr = [];
      for (let i = 0; i < h.value; i++) { arr.push(decodeValue(state)); }
      return arr;
    }
    case 5: { // map
      const obj = {};
      for (let i = 0; i < h.value; i++) {
        const k = decodeValue(state);
        obj[k] = decodeValue(state);
      }
      return obj;
    }
    case 7: // simple
      if (h.info === 20) { return false; }
      if (h.info === 21) { return true; }
      if (h.info === 22) { return null; }
      return h.value;
    default:
      throw new Error('unsupported CBOR major type: ' + h.major);
  }
}
