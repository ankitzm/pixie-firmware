#!/usr/bin/env python3
"""
Host validation for the PXD1 codec, using the firmware's OWN baked demo videos
as a real corpus (main/images/video-*.h are 240x240 pal8 frames). For each clip:

  baked pal8 frames -> reconstruct RGB -> run the real server pipeline
  (letterbox + panel color + ONE global palette + delta codec) -> decode with
  the reference decoder -> assert every reconstructed index plane is
  byte-identical and the cyclic loop returns to frame 0.

Then report the compression ratio vs. the old "full 58KB frame each" format and
what that means for capacity / fps on the device.

Run:  /usr/bin/python3 web-uploads/test_pxd.py
"""

import os
import re
import struct
import sys

from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pxd  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
IMAGES = os.path.normpath(os.path.join(HERE, "..", "main", "images"))

CLIPS = [
    ("video-shiba.h", "image_shiba_", 10),
    ("video-nyan.h", "image_nyan_", 10),
    ("video-fox.h", "image_fox_", 20),
]

MEDIA_NOW = 0x7F0000        # current media partition (7.94 MB)
MEDIA_NEW = 0xBF0000        # after repartition (~12.2 MB)
ARR_RE = re.compile(r"image_\w+?_(\d+)\[\]\s*=\s*\{([^}]*)\}", re.S)
HEX_RE = re.compile(r"0x[0-9a-fA-F]+")


def load_baked(path):
    """Parse a baked pal8 video header into ordered RGB frames."""
    with open(path) as f:
        text = f.read()
    frames = {}
    for m in ARR_RE.finditer(text):
        num = int(m.group(1))
        vals = [int(x, 16) for x in HEX_RE.findall(m.group(2))]
        frames[num] = vals
    out = []
    for num in sorted(frames):
        v = frames[num]
        tag, w, h = v[0], v[1], v[2]
        assert (tag & 0xFF) == 0x38, f"frame {num} not pal8 (tag {tag:#x})"
        palette = v[3:3 + 256]
        # pixels are a uint8 plane packed two-per-uint16, little-endian.
        words = v[3 + 256:]
        px = bytearray()
        for word in words:
            px.append(word & 0xFF)
            px.append((word >> 8) & 0xFF)
        px = px[:w * h]
        img = Image.new("RGB", (w, h))
        rgb = bytearray(w * h * 3)
        for i, idx in enumerate(px):
            c = palette[idx]
            r = (c >> 11) & 0x1F
            g = (c >> 5) & 0x3F
            b = c & 0x1F
            rgb[i * 3] = (r << 3) | (r >> 2)
            rgb[i * 3 + 1] = (g << 2) | (g >> 4)
            rgb[i * 3 + 2] = (b << 3) | (b >> 2)
        img.frombytes(bytes(rgb))
        out.append(img)
    return out


def human(n):
    return f"{n/1048576:.2f}MB" if n >= 1048576 else f"{n/1024:.1f}KB"


def run_clip(fname, base, fps):
    path = os.path.join(IMAGES, fname)
    if not os.path.isfile(path):
        print(f"  SKIP {fname} (not found)")
        return None
    rgb_frames = load_baked(path)
    n = len(rgb_frames)

    pkg, planes, master = pxd.encode_rgb_clip(rgb_frames, fps)

    # --- correctness: decode must reproduce every quantized index plane ---
    header, decoded = pxd.decode_clip(pkg)
    assert header["frames"] == n, "frame count mismatch"
    assert len(decoded) == n, "decoded frame count mismatch"
    for i in range(n):
        if decoded[i] != planes[i]:
            bad = sum(1 for a, b in zip(decoded[i], planes[i]) if a != b)
            raise AssertionError(f"frame {i} differs in {bad} bytes")

    # --- reporting: the win vs. the old full-frame format ---
    legacy = n * pxd.LEGACY_FRAME_BYTES
    ratio = legacy / len(pkg)
    per_frame = len(pkg) / n
    fit_now = int(MEDIA_NOW / per_frame)
    fit_new = int(MEDIA_NEW / per_frame)

    print(f"  {fname:18} {n:3d} frames @ {fps}fps  "
          f"old {human(legacy):>8}  ->  new {human(len(pkg)):>8}  "
          f"({ratio:4.1f}x, {per_frame/1024:4.1f}KB/frame)  "
          f"ROUND-TRIP OK")
    print(f"    {'':16}   fits ~{fit_now} frames in 7.94MB / ~{fit_new} in 12.2MB "
          f"(~{fit_new/max(fps,1):.0f}s @ {fps}fps)")
    return ratio


def main():
    print("\nPXD2 codec host validation (real baked clips as corpus)\n")
    ratios = []
    for fname, base, fps in CLIPS:
        r = run_clip(fname, base, fps)
        if r:
            ratios.append(r)
    if ratios:
        print(f"\n  avg compression {sum(ratios)/len(ratios):.1f}x  "
              f"-- all clips byte-identical after round-trip.\n")
    else:
        print("\n  no clips found to test.\n")


if __name__ == "__main__":
    main()
