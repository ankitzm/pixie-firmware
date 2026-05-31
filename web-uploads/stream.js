// Uploads a whole clip to the device's flash, then tells it to play.
//
// The server returns a .pxc package: a header plus the raw concatenation of
// full 240x240 pal8 frames (each `frameBytes`). We push the body into device
// flash in chunks, then `clipPlay` starts smooth local playback. The browser
// is not involved in playback at all after upload.
//
// Protocol (FSP RPC, one message in flight):
//   clipCaps  {}                       -> {ok, frameBytes, partBytes, chunk, ready}
//   clipBegin {frames, fps, bytes}     -> erase; {ok, frames}
//   clipChunk {off, data:<=chunk>}     -> write to flash@off; {ok, off}
//   clipPlay  {}                       -> start loop; {ok, frames}

const CHUNK = 8192;   // bytes per clipChunk (4-byte aligned; <= device 'chunk')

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

  // pkg: { frameCount, fps, frameBytes, body:Uint8Array }
  async upload(pkg, onProgress) {
    this.aborted = false;
    const { frameCount, fps, frameBytes, body } = pkg;
    const bytes = frameCount * frameBytes;
    if (body.length < bytes) { throw new Error('package shorter than declared'); }

    await this.conn.call('clipBegin', { frames: frameCount, fps, bytes });

    // Flash writes need 4-byte aligned offset AND length. CHUNK is aligned;
    // pad the final partial chunk up to a multiple of 4 with zeros.
    let off = 0;
    while (off < bytes) {
      if (this.aborted) { throw new Error('aborted'); }
      let end = Math.min(off + CHUNK, bytes);
      let slice = body.subarray(off, end);
      if (slice.length & 3) {
        const padded = new Uint8Array((slice.length + 3) & ~3);
        padded.set(slice);
        slice = padded;
      }
      await this.conn.call('clipChunk', { off, data: slice });
      off += slice.length;
      if (onProgress) { onProgress(Math.min(off, bytes), bytes); }
    }

    await this.conn.call('clipPlay', {});
  }
}

// Parse the server .pxc package.
export function parsePxc(buf) {
  const dv = new DataView(buf);
  if (dv.getUint32(0, false) !== 0x50584331 /* 'PXC1' */) {
    throw new Error('bad package from server');
  }
  const frameCount = dv.getUint16(4, true);
  const fps = dv.getUint16(6, true);
  const frameBytes = dv.getUint32(8, true);
  const body = new Uint8Array(buf, 12);
  return { frameCount, fps, frameBytes, body };
}
