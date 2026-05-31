// Orchestrates pushing frames to the device over FSP.
//
// Per frame:  strmBegin(seq, w, h, palette) -> strmRows x N -> strmShow(seq)
// Frames are at the media's native aspect (longest side <= STREAM_MAX); the
// device upscales + letterboxes to 240x240. Each call awaits the device reply
// before the next (one message in flight). The device sets the pace.

// Keep each strip's data (h * w bytes) well under the 16KB FSP message cap.
const MAX_STRIP_BYTES = 11000;

export class Streamer {
  constructor(conn) {
    this.conn = conn;
    this.seq = 0;
    this.caps = null;
    this.running = false;
  }

  async queryCaps() {
    this.caps = await this.conn.call('strmCaps', {});
    return this.caps;
  }

  // Push one frame: { palette:Uint8Array(512), indices:Uint8Array(w*h), w, h }
  async pushFrame(frame) {
    const { w, h, palette, indices } = frame;
    const seq = (this.seq = (this.seq + 1) & 0x7fffffff);

    // begin (retry on BUSY)
    for (let attempt = 0; ; attempt++) {
      try {
        await this.conn.call('strmBegin', { seq, w, h, pal: palette });
        break;
      } catch (err) {
        if (err.code === 0x91 && attempt < 20) {
          await new Promise((r) => setTimeout(r, 25));
          continue;
        }
        throw err;
      }
    }

    // rows: as many content rows as fit under the strip cap
    const rowsPerStrip = Math.max(1, Math.floor(MAX_STRIP_BYTES / w));
    for (let y = 0; y < h; y += rowsPerStrip) {
      const sh = Math.min(rowsPerStrip, h - y);
      const data = indices.subarray(y * w, (y + sh) * w);
      await this.conn.call('strmRows', { seq, y, h: sh, data: new Uint8Array(data) });
    }

    await this.conn.call('strmShow', { seq });
  }

  async loop(frames, { fps = 30, onTick } = {}) {
    this.running = true;
    const minInterval = 1000 / fps;
    let i = 0;
    while (this.running && frames.length) {
      const t0 = performance.now();
      await this.pushFrame(frames[i % frames.length]);
      i++;
      if (onTick) { onTick(i, performance.now() - t0); }
      const elapsed = performance.now() - t0;
      if (elapsed < minInterval) {
        await new Promise((r) => setTimeout(r, minInterval - elapsed));
      }
    }
  }

  stop() { this.running = false; }
}
