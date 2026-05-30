// Frame encoding: RGBA (from a 240x240 canvas) -> pal8 for the Pixie.
//
// Output format matches the device's pal8 blob and the firmware panel:
//   palette: Uint8Array(512)  -> 256 RGB565 entries, little-endian
//   indices: Uint8Array(57600) -> one palette index per pixel, row-major
//
// The device frame buffer is [tag,w,h, palette(512), pixels(57600)]; the
// panel writes tag/w/h itself and receives `palette` in strmBegin and
// `indices` strips in strmRows.

export const FRAME_W = 240;
export const FRAME_H = 240;
export const PIXELS = FRAME_W * FRAME_H; // 57600

function rgbTo565(r, g, b) {
  return ((r & 0xf8) << 8) | ((g & 0xfc) << 3) | (b >> 3);
}

// Median-cut quantization to <=256 colors. Returns { palette565: Uint16Array,
// lookup: function(r,g,b)->index }. Kept simple and fast enough for ~1-2 fps.
function medianCut(pixels /* Uint8ClampedArray RGBA */, maxColors) {
  // Collect unique-ish samples (subsample for speed on big frames)
  const points = [];
  for (let i = 0; i < pixels.length; i += 4) {
    points.push([pixels[i], pixels[i + 1], pixels[i + 2]]);
  }

  function box(pts) {
    const min = [255, 255, 255], max = [0, 0, 0];
    for (const p of pts) {
      for (let c = 0; c < 3; c++) {
        if (p[c] < min[c]) { min[c] = p[c]; }
        if (p[c] > max[c]) { max[c] = p[c]; }
      }
    }
    return { pts, min, max };
  }

  let boxes = [box(points)];
  while (boxes.length < maxColors) {
    // Split the box with the largest channel range
    let bi = -1, bestRange = -1, bestAxis = 0;
    for (let i = 0; i < boxes.length; i++) {
      const b = boxes[i];
      if (b.pts.length < 2) { continue; }
      for (let c = 0; c < 3; c++) {
        const range = b.max[c] - b.min[c];
        if (range > bestRange) { bestRange = range; bi = i; bestAxis = c; }
      }
    }
    if (bi < 0) { break; }

    const b = boxes[bi];
    b.pts.sort((p, q) => p[bestAxis] - q[bestAxis]);
    const mid = b.pts.length >> 1;
    const left = box(b.pts.slice(0, mid));
    const right = box(b.pts.slice(mid));
    boxes.splice(bi, 1, left, right);
  }

  // Average color per box = palette entry
  const palette565 = new Uint16Array(256);
  const paletteRGB = [];
  for (let i = 0; i < boxes.length; i++) {
    const pts = boxes[i].pts;
    let r = 0, g = 0, bl = 0;
    for (const p of pts) { r += p[0]; g += p[1]; bl += p[2]; }
    const n = Math.max(1, pts.length);
    r = Math.round(r / n); g = Math.round(g / n); bl = Math.round(bl / n);
    paletteRGB.push([r, g, bl]);
    palette565[i] = rgbTo565(r, g, bl);
  }
  // Fill any unused slots with the last color
  for (let i = boxes.length; i < 256; i++) {
    palette565[i] = palette565[boxes.length - 1] || 0;
    paletteRGB.push(paletteRGB[boxes.length - 1] || [0, 0, 0]);
  }

  // Nearest-color lookup (linear scan over <=256 entries)
  const lookup = (r, g, b) => {
    let best = 0, bestDist = Infinity;
    for (let i = 0; i < paletteRGB.length; i++) {
      const p = paletteRGB[i];
      const dr = r - p[0], dg = g - p[1], db = b - p[2];
      const d = dr * dr + dg * dg + db * db;
      if (d < bestDist) { bestDist = d; best = i; }
    }
    return best;
  };

  return { palette565, lookup };
}

// Encode a 240x240 RGBA buffer to { palette: Uint8Array(512),
// indices: Uint8Array(57600) }.
export function encodeFrame(rgba) {
  const { palette565, lookup } = medianCut(rgba, 256);

  // Palette as little-endian RGB565 bytes
  const palette = new Uint8Array(512);
  for (let i = 0; i < 256; i++) {
    palette[i * 2] = palette565[i] & 0xff;
    palette[i * 2 + 1] = (palette565[i] >> 8) & 0xff;
  }

  // Indices
  const indices = new Uint8Array(PIXELS);
  for (let i = 0, p = 0; i < rgba.length; i += 4, p++) {
    indices[p] = lookup(rgba[i], rgba[i + 1], rgba[i + 2]);
  }

  return { palette, indices };
}

// Draw an image/video frame source onto a 240x240 canvas (cover-fit) and
// return its RGBA buffer.
export function drawToFrame(ctx, source, sw, sh) {
  // cover-fit: scale so the smaller dimension fills, center-crop
  const scale = Math.max(FRAME_W / sw, FRAME_H / sh);
  const dw = sw * scale, dh = sh * scale;
  const dx = (FRAME_W - dw) / 2, dy = (FRAME_H - dh) / 2;
  ctx.fillStyle = '#000';
  ctx.fillRect(0, 0, FRAME_W, FRAME_H);
  ctx.drawImage(source, dx, dy, dw, dh);
  return ctx.getImageData(0, 0, FRAME_W, FRAME_H).data;
}
