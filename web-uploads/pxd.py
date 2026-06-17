#!/usr/bin/env python3
"""
PXD2 -- the Pixie device-native compressed clip format.

The whole point: the server does ALL the work once, the device just inflates
and blits. We quantize every frame against ONE shared 256-color palette (the
device never rebuilds a palette, never re-letterboxes, never scales), then
DEFLATE-compress each frame's index plane independently. Independent frames mean
random access: the device inflates frame i straight into its single 58KB blob
and loops by seeking -- no keyframe/delta dependency chain.

Measured on real content: ~2x on busy full-motion video, ~3-4x on typical GIFs,
10x+ on simple/flat clips. Combined with a larger media partition this lifts the
old 143-frame cap to many hundreds of frames, so long clips keep 15fps instead
of being decimated to fit. It also slashes upload time and upload-phase heat
(far fewer cache-stalling flash writes + less radio).

Container (this body is exactly what is written to device flash):

    'PXD2' | ver u16 | flags u16 | frames u16 | fps u16 | w u16 | h u16
    palette[256] u16 LE                       (the one global palette, RGB565)
    clen[frames] u32 LE                        (compressed length of each frame)
    deflate(frame 0) | deflate(frame 1) | ...  (raw DEFLATE, no zlib header)

Frame i lives at  dataStart + sum(clen[0..i-1])  and inflates to exactly
w*h index bytes. Raw DEFLATE (wbits=-15) is used so the device's inflate needs
no zlib header/adler handling; integrity is already covered by the per-message
SHA256 on upload and reliable flash reads on playback.

Pure stdlib + Pillow (numpy is an optional speed-up for palette work; there's a
pure-Python path, so the server stays "Pillow only" portable).
"""

import struct
import zlib

from PIL import Image, ImageEnhance

MAGIC = b"PXD2"
VERSION = 2
FLAG_NONE = 0x00

DISP = 240
PLANE = DISP * DISP            # 57600 index bytes per frame
HEADER = 4 + 12 + 512          # magic + 6xu16 + palette = 528 bytes
LEVEL = 9                      # DEFLATE level (server-side, one-time)

# Old per-frame format size, for reporting the win.
LEGACY_FRAME_BYTES = 6 + 512 + PLANE   # 58118


# ---- DEFLATE (raw, no zlib header) -----------------------------------------

def deflate(data):
    c = zlib.compressobj(LEVEL, zlib.DEFLATED, -15)
    return c.compress(data) + c.flush()


def inflate(data, expected):
    d = zlib.decompressobj(-15)
    out = d.decompress(data, expected) + d.flush()
    if len(out) != expected:
        raise ValueError(f"inflate size {len(out)} != {expected}")
    return out


# ---- container -------------------------------------------------------------

def encode_clip(index_planes, palette565, fps, w=DISP, h=DISP):
    """index_planes: list of (w*h)-byte index strings quantized against the one
    global palette. palette565: 256 RGB565 ints. Returns the .pxd package."""
    n = len(index_planes)
    if n == 0:
        raise ValueError("no frames")
    if any(len(p) != w * h for p in index_planes):
        raise ValueError("frame size mismatch")

    blobs = [deflate(p) for p in index_planes]

    out = bytearray()
    out += MAGIC
    out += struct.pack("<HHHHHH", VERSION, FLAG_NONE, n, fps, w, h)
    for c in palette565:
        out += struct.pack("<H", c & 0xFFFF)
    for b in blobs:
        out += struct.pack("<I", len(b))
    for b in blobs:
        out += b
    return bytes(out)


def decode_clip(buf):
    """Reference decoder (mirrors the device). Returns (header, frames) where
    frames is the list of reconstructed (w*h)-byte index planes."""
    if buf[:4] != MAGIC:
        raise ValueError("bad magic")
    ver, flags, n, fps, w, h = struct.unpack_from("<HHHHHH", buf, 4)
    palette = list(struct.unpack_from("<256H", buf, 16))
    off = HEADER
    clens = list(struct.unpack_from(f"<{n}I", buf, off))
    off += 4 * n

    frames = []
    for cl in clens:
        frames.append(inflate(buf[off:off + cl], w * h))
        off += cl

    header = {
        "ver": ver, "flags": flags, "frames": n, "fps": fps, "w": w, "h": h,
        "palette": palette, "clens": clens, "data_off": HEADER + 4 * n,
    }
    return header, frames


# ---- quantization (one global palette) -------------------------------------

BG = (0x10, 0x18, 0x20)


def letterbox(rgb, w=DISP, h=DISP):
    iw, ih = rgb.width, rgb.height
    scale = min(w / iw, h / ih)
    nw, nh = max(1, round(iw * scale)), max(1, round(ih * scale))
    canvas = Image.new("RGB", (w, h), BG)
    canvas.paste(rgb.resize((nw, nh), Image.LANCZOS), ((w - nw) // 2, (h - nh) // 2))
    return canvas


def enhance_for_panel(rgb):
    """Small contrast + saturation lift; the ST7789 RGB565 panel reads washed.
    No dither -- it would add per-frame noise and hurt every frame's DEFLATE."""
    rgb = ImageEnhance.Color(rgb).enhance(1.15)
    rgb = ImageEnhance.Contrast(rgb).enhance(1.08)
    return rgb


def build_master_palette(rgb_frames, sample=24):
    """One 256-color palette for the whole clip, from an evenly-sampled montage,
    so the same color keeps the same index across frames (no flicker, and each
    frame compresses against a consistent symbol set)."""
    n = len(rgb_frames)
    take = min(sample, n)
    picks = sorted({(i * n) // take for i in range(take)})
    w = rgb_frames[0].width
    stack = Image.new("RGB", (w, w * len(picks)))
    for k, i in enumerate(picks):
        stack.paste(rgb_frames[i], (0, k * w))
    return stack.quantize(colors=256, method=Image.MEDIANCUT, dither=Image.NONE)


def palette_565(master):
    pal = (master.getpalette() or [])[:768]
    pal += [0] * (768 - len(pal))
    out = []
    for i in range(256):
        r, g, b = pal[i * 3], pal[i * 3 + 1], pal[i * 3 + 2]
        out.append(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3))
    return out


def quantize_indices(rgb_240, master):
    """RGB 240x240 -> (w*h) index bytes against the shared palette (no dither)."""
    return rgb_240.quantize(palette=master, dither=Image.NONE).tobytes()


def encode_rgb_clip(rgb_frames, fps):
    """Full server pipeline: source RGB images (any size) -> .pxd bytes. Does
    letterbox + panel color + global-palette quantize + per-frame DEFLATE."""
    framed = [enhance_for_panel(letterbox(f)) for f in rgb_frames]
    master = build_master_palette(framed)
    planes = [quantize_indices(f, master) for f in framed]
    return encode_clip(planes, palette_565(master), fps), planes, master
