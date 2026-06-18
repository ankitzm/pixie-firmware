// Uploads a whole PXD2 clip to the device's flash, then tells it to play.
//
// The server returns a PXD2 package: a header + per-frame directory + the
// DEFLATE'd frames (see pxd.py). Unlike the old format we upload the WHOLE file
// (header included) to flash offset 0 -- the device parses the header/directory
// from flash at clipPlay and inflates each frame on demand. The browser is not
// involved in playback at all.
//
// Protocol (FSP RPC, one message in flight -- the device hard-enforces this):
//   clipCaps  {}                       -> {ok, partBytes, chunk, ready}
//   clipBegin {frames, fps, bytes}     -> erase; {ok, frames}
//   clipChunk {off, data:<=chunk>}     -> write to flash@off; {ok, off}
//   clipPlay  {}                       -> parse header + start loop; {ok, frames}

const CHUNK = 15360;  // bytes per clipChunk -- near the 16KB FSP message cap, to
                      // minimise per-chunk round-trips (erase is decoupled now)

export class Uploader {
  constructor(conn) {
    this.conn = conn;
    this.caps = null;
    this.aborted = false;
  }

  async queryCaps() {
    this.caps = await this.conn.call('clipCaps', {});
    return this.caps;
  }

  abort() { this.aborted = true; }

  // pkg: { frameCount, fps, bytes, body:Uint8Array }  (body = the whole .pxd)
  // onProgress(done,total,chunkIndex); log(msg) for per-phase diagnostics.
  async upload(pkg, onProgress, log) {
    this.aborted = false;
    const { frameCount, fps, bytes, body } = pkg;
    if (body.length < bytes) { throw new Error('package shorter than declared'); }
    const say = log || (() => {});

    const nChunks = Math.ceil(bytes / CHUNK);
    say(`clipBegin → ${frameCount} frames @ ${fps}fps, ${(bytes / 1048576).toFixed(2)}MB in ${nChunks} chunks`);
    const begin = await this.conn.call('clipBegin', { frames: frameCount, fps, bytes });
    say(`clipBegin ok (device erased, ready). Sending chunks…`);

    // Flash writes need a 4-byte aligned offset AND length. CHUNK is aligned;
    // pad the final partial chunk up to a multiple of 4 with zeros (the device
    // ignores bytes past the package -- it uses the directory to find frames).
    let off = 0, idx = 0;
    while (off < bytes) {
      if (this.aborted) { throw new Error('aborted by user'); }
      const end = Math.min(off + CHUNK, bytes);
      let slice = body.subarray(off, end);
      if (slice.length & 3) {
        const padded = new Uint8Array((slice.length + 3) & ~3);
        padded.set(slice);
        slice = padded;
      }
      try {
        await this.conn.call('clipChunk', { off, data: slice });
      } catch (err) {
        say(`clipChunk #${idx} (off=${off}) FAILED: ${err.message}${err.code != null ? ' [code ' + err.code + ']' : ''}`);
        throw err;
      }
      off += slice.length;
      idx++;
      if (onProgress) { onProgress(Math.min(off, bytes), bytes, idx); }
    }

    say(`all ${nChunks} chunks written → clipPlay`);
    // clipPlay may also wipe leftover old-clip flash, so allow extra time.
    await this.conn.call('clipPlay', {}, 60000);
    say(`clipPlay ok → looping on device`);
    return begin;
  }
}

// Parse the server PXD2 package header. Returns the whole file as `body` (to be
// written to flash at offset 0) plus the fields needed for display/clipBegin.
export function parsePxd(buf) {
  const dv = new DataView(buf);
  if (dv.getUint32(0, false) !== 0x50584432 /* 'PXD2' */) {
    throw new Error('bad package from server');
  }
  const frameCount = dv.getUint16(8, true);
  const fps = dv.getUint16(10, true);
  const w = dv.getUint16(12, true);
  const h = dv.getUint16(14, true);
  const body = new Uint8Array(buf);
  return { frameCount, fps, w, h, bytes: body.length, body };
}

// Decode a single PXD2 frame's index plane to RGBA for the preview canvas.
// Uses the browser's DecompressionStream to inflate the raw-DEFLATE frame.
export async function decodePxdFrame(pkg, frameIdx, DISP) {
  const dv = new DataView(pkg.body.buffer, pkg.body.byteOffset);
  const n = pkg.frameCount;
  const palOff = 16;
  const dirOff = 16 + 512;
  const dataOff = dirOff + 4 * n;
  let off = dataOff;
  for (let i = 0; i < frameIdx; i++) { off += dv.getUint32(dirOff + 4 * i, true); }
  const clen = dv.getUint32(dirOff + 4 * frameIdx, true);
  const comp = pkg.body.subarray(off, off + clen);

  const ds = new DecompressionStream('deflate-raw');
  const plane = new Uint8Array(await new Response(
    new Blob([comp]).stream().pipeThrough(ds)).arrayBuffer());

  const out = new Uint8ClampedArray(DISP * DISP * 4);
  for (let i = 0; i < DISP * DISP; i++) {
    const c = dv.getUint16(palOff + plane[i] * 2, true);
    const r = (c >> 11) & 0x1f, g = (c >> 5) & 0x3f, b = c & 0x1f;
    out[i * 4] = (r << 3) | (r >> 2);
    out[i * 4 + 1] = (g << 2) | (g >> 4);
    out[i * 4 + 2] = (b << 3) | (b >> 2);
    out[i * 4 + 3] = 255;
  }
  return new ImageData(out, DISP, DISP);
}
