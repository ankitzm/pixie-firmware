// Frame encoding: RGBA (from a canvas) -> pal8 for the Pixie.
//
// Output matches the device pal8 blob: a 256-entry RGB565 palette + 1 byte
// per pixel. The panel-stream firmware nearest-neighbor upscales + letterboxes
// whatever WxH we send to fill its 240x240 screen, so a smaller frame = fewer
// bytes over BLE = smoother playback, at the cost of sharpness.
//
// Speed: we use a FIXED 256-color palette plus a precomputed 15-bit inverse
// lookup table (32768 entries, built once). Every pixel is then a single LUT
// read instead of a 256-entry nearest-color scan -- this is what stops the
// browser freezing on upload.

export const FRAME_W = 240;   // device screen
export const FRAME_H = 240;

// Longest-side budget for the streamed frame (<= 240). The frame is encoded
// at the media's native aspect ratio scaled so its longest side == this, and
// the DEVICE upscales + letterboxes to fill 240x240. Smaller = fewer bytes
// over BLE = smoother playback. 160 is a good default; 128 is smoother/softer.
let STREAM_MAX = 160;

export function setStreamMax(n) {
  STREAM_MAX = Math.max(16, Math.min(FRAME_W, n | 0));
}
export function getStreamMax() { return STREAM_MAX; }

// Given source w x h, return the encode dims at native aspect, longest
// side == STREAM_MAX (never upscaled beyond source or 240).
export function fitDims(sw, sh) {
  const longest = Math.max(sw, sh);
  const cap = Math.min(STREAM_MAX, longest, FRAME_W);
  const scale = cap / longest;
  const w = Math.max(1, Math.round(sw * scale));
  const h = Math.max(1, Math.round(sh * scale));
  return { w: Math.min(w, FRAME_W), h: Math.min(h, FRAME_H) };
}

function rgbTo565(r, g, b) {
  return ((r & 0xf8) << 8) | ((g & 0xfc) << 3) | (b >> 3);
}

// ---- Fixed palette: a 6x7x6 = 252-color RGB cube + 4 grays ----------------
// Spread levels evenly across each channel. More green steps than R/B because
// the eye is most sensitive to green. 252 + 4 grays = 256 entries.
const R_LEVELS = [0, 51, 102, 153, 204, 255];          // 6
const G_LEVELS = [0, 42, 85, 128, 170, 212, 255];      // 7
const B_LEVELS = [0, 51, 102, 153, 204, 255];          // 6
const EXTRA_GRAYS = [32, 96, 160, 224];                // fill to 256

const palette565 = new Uint16Array(256);   // RGB565, for the wire
const paletteRGB = new Uint8Array(256 * 3); // RGB888, for building the LUT
(function buildPalette() {
  let i = 0;
  for (const r of R_LEVELS) {
    for (const g of G_LEVELS) {
      for (const b of B_LEVELS) {
        paletteRGB[i * 3] = r;
        paletteRGB[i * 3 + 1] = g;
        paletteRGB[i * 3 + 2] = b;
        palette565[i] = rgbTo565(r, g, b);
        i++;
      }
    }
  }
  for (const v of EXTRA_GRAYS) {
    paletteRGB[i * 3] = v; paletteRGB[i * 3 + 1] = v; paletteRGB[i * 3 + 2] = v;
    palette565[i] = rgbTo565(v, v, v);
    i++;
  }
})();

// ---- 15-bit inverse LUT: (r5,g5,b5) -> nearest palette index --------------
// Built once at module load (~32768 * 256 distance checks, tens of ms).
const INV_LUT = new Uint8Array(32768);
(function buildInverseLut() {
  for (let key = 0; key < 32768; key++) {
    // expand 5-bit channel to 8-bit (center of the bucket)
    const r = ((key >> 10) & 0x1f) * 255 / 31;
    const g = ((key >> 5) & 0x1f) * 255 / 31;
    const b = (key & 0x1f) * 255 / 31;
    let best = 0, bestD = Infinity;
    for (let p = 0; p < 256; p++) {
      const dr = r - paletteRGB[p * 3];
      const dg = g - paletteRGB[p * 3 + 1];
      const db = b - paletteRGB[p * 3 + 2];
      const d = dr * dr + dg * dg + db * db;
      if (d < bestD) { bestD = d; best = p; }
    }
    INV_LUT[key] = best;
  }
})();

// The fixed palette as little-endian RGB565 bytes (same every frame).
const PALETTE_BYTES = new Uint8Array(512);
for (let i = 0; i < 256; i++) {
  PALETTE_BYTES[i * 2] = palette565[i] & 0xff;
  PALETTE_BYTES[i * 2 + 1] = (palette565[i] >> 8) & 0xff;
}

export function getPaletteBytes() { return PALETTE_BYTES; }

// Encode an RGBA buffer (w*h) to a Uint8Array of indices.
// One LUT read per pixel -- no per-frame analysis, no nearest-color scan.
export function encodeIndices(rgba) {
  const n = rgba.length >> 2;
  const indices = new Uint8Array(n);
  for (let i = 0, p = 0; p < n; i += 4, p++) {
    const key = ((rgba[i] >> 3) << 10) | ((rgba[i + 1] >> 3) << 5) |
      (rgba[i + 2] >> 3);
    indices[p] = INV_LUT[key];
  }
  return indices;
}

// Draw a source (image/video frame) onto a canvas sized to the media's native
// aspect (longest side == STREAM_MAX), filling it edge-to-edge (no padding --
// the DEVICE adds letterbox bars). Returns { rgba, w, h }.
//
// The caller passes a canvas + ctx; this resizes the canvas to the fit dims.
export function drawToFit(canvas, ctx, source, sw, sh) {
  const { w, h } = fitDims(sw, sh);
  if (canvas.width !== w || canvas.height !== h) {
    canvas.width = w; canvas.height = h;
  }
  ctx.imageSmoothingEnabled = true;
  ctx.drawImage(source, 0, 0, w, h);
  return { rgba: ctx.getImageData(0, 0, w, h).data, w, h };
}

// Encode an RGBA buffer (w*h) to { palette, indices, w, h }.
export function encodeFrame(rgba, w, h) {
  return { palette: PALETTE_BYTES, indices: encodeIndices(rgba), w, h };
}
