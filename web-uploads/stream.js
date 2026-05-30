// Orchestrates pushing frames to the device over FSP.
//
// Per frame:  strmBegin(seq, palette) -> strmRows x N -> strmShow(seq)
// Each call awaits the device reply before the next (one message in flight).
// The device sets the pace: we only send the next frame once strmShow resolves,
// so a slow BLE link naturally throttles us (back-pressure).

import { FRAME_W, FRAME_H } from './encode.js';

const STRIP_ROWS = 48;                  // 48*240 = 11520 bytes < 16KB cap
const STRIPS = FRAME_H / STRIP_ROWS;    // 5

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

  // Push a single { palette: Uint8Array(512), indices: Uint8Array(57600) }.
  async pushFrame(frame) {
    const seq = (this.seq = (this.seq + 1) & 0x7fffffff);

    // strmBegin can return BUSY if the device hasn't shown the previous frame
    // yet; retry a few times with a short wait.
    for (let attempt = 0; ; attempt++) {
      try {
        await this.conn.call('strmBegin', { seq, pal: frame.palette });
        break;
      } catch (err) {
        if (err.code === 0x91 && attempt < 20) {
          await new Promise((r) => setTimeout(r, 25));
          continue;
        }
        throw err;
      }
    }

    for (let s = 0; s < STRIPS; s++) {
      const y = s * STRIP_ROWS;
      const data = frame.indices.subarray(y * FRAME_W,
        (y + STRIP_ROWS) * FRAME_W);
      await this.conn.call('strmRows', {
        seq, y, h: STRIP_ROWS, data: new Uint8Array(data),
      });
    }

    await this.conn.call('strmShow', { seq });
  }

  // Loop frames (an array of encoded frames) until stop() is called.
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
