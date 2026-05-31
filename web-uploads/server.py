#!/usr/bin/env python3
"""
Firefly Pixie media preprocessing server.

Does ALL the heavy lifting off-device: decode (any Pillow-supported image or
GIF; video via ffmpeg if installed) -> resize to fit -> adaptive-palette
quantize to the device's native pal8 format -> pack into a compact binary the
browser forwards over BLE. The browser becomes a dumb pipe; the device does
zero decode/quantize.

Run with the interpreter that has Pillow + numpy (on macOS that's the system
python3):
    /usr/bin/python3 web-uploads/server.py
then open http://localhost:8000

No third-party install needed (uses stdlib http.server + Pillow + numpy).
Video formats additionally require `ffmpeg` on PATH (brew install ffmpeg).
"""

import io
import os
import json
import shutil
import struct
import subprocess
import sys
import tempfile
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

try:
    from PIL import Image, ImageSequence
except ImportError:
    sys.exit("Pillow not found. Run with a python3 that has Pillow, e.g.\n"
             "  /usr/bin/python3 web-uploads/server.py")

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
PORT = int(os.environ.get("PIXIE_PORT", "8000"))

# Device screen is 240x240. The device upscales + letterboxes, so we emit
# frames at the media's native aspect with the longest side capped here.
DEFAULT_MAX = 160
HARD_MAX = 240

# Cap total frames so a clip can't take forever to push over BLE.
MAX_FRAMES = 120

FFMPEG = shutil.which("ffmpeg")


# ---- pal8 conversion -------------------------------------------------------

def fit_dims(w, h, longest):
    longest = max(16, min(HARD_MAX, longest))
    big = max(w, h)
    if big <= longest:
        return w, h
    scale = longest / big
    return max(1, round(w * scale)), max(1, round(h * scale))


def quantize_frame(rgb_img, longest):
    """RGB PIL image -> (w, h, palette_bytes(512), index_bytes(w*h)).

    Uses Pillow's adaptive median-cut palette (far better color than a fixed
    palette), then converts the RGB888 palette to little-endian RGB565.
    """
    w, h = fit_dims(rgb_img.width, rgb_img.height, longest)
    if (w, h) != (rgb_img.width, rgb_img.height):
        rgb_img = rgb_img.resize((w, h), Image.LANCZOS)

    # Adaptive 256-color palette, no dithering (cleaner on a small screen).
    pal_img = rgb_img.quantize(colors=256, method=Image.MEDIANCUT, dither=Image.NONE)

    # Indices, one byte per pixel, row-major.
    indices = pal_img.tobytes()  # len == w*h

    # Palette: PIL gives a flat [r,g,b, r,g,b, ...] up to 256*3.
    pal = pal_img.getpalette() or []
    pal = pal[: 256 * 3] + [0] * (256 * 3 - len(pal))
    palette = bytearray(512)
    for i in range(256):
        r, g, b = pal[i * 3], pal[i * 3 + 1], pal[i * 3 + 2]
        c = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)  # RGB565
        palette[i * 2] = c & 0xFF
        palette[i * 2 + 1] = (c >> 8) & 0xFF

    return w, h, bytes(palette), indices


# ---- decoders --------------------------------------------------------------

def decode_image_or_gif(data, longest):
    """Return a list of (w,h,palette,indices) frames + fps."""
    img = Image.open(io.BytesIO(data))
    frames = []
    fps = 10

    is_animated = getattr(img, "is_animated", False)
    if is_animated:
        # Use durations to estimate fps; default 10.
        durations = []
        for frame in ImageSequence.Iterator(img):
            rgb = frame.convert("RGB")  # PIL composites disposal internally
            frames.append(quantize_frame(rgb, longest))
            durations.append(frame.info.get("duration", 100) or 100)
            if len(frames) >= MAX_FRAMES:
                break
        avg_ms = sum(durations) / len(durations) if durations else 100
        fps = max(1, min(30, round(1000 / avg_ms)))
    else:
        frames.append(quantize_frame(img.convert("RGB"), longest))

    return frames, fps


def decode_video(data, suffix, longest):
    """Use ffmpeg to extract frames (capped), then quantize each."""
    if not FFMPEG:
        raise RuntimeError("video needs ffmpeg (brew install ffmpeg)")

    with tempfile.TemporaryDirectory() as td:
        inp = os.path.join(td, "in" + suffix)
        with open(inp, "wb") as f:
            f.write(data)
        # Extract up to MAX_FRAMES at ~10fps as PNGs.
        out = os.path.join(td, "f%04d.png")
        subprocess.run(
            [FFMPEG, "-i", inp, "-vf", "fps=10", "-frames:v", str(MAX_FRAMES),
             "-y", out],
            check=True, capture_output=True,
        )
        frames = []
        for name in sorted(os.listdir(td)):
            if not name.endswith(".png"):
                continue
            with Image.open(os.path.join(td, name)) as im:
                frames.append(quantize_frame(im.convert("RGB"), longest))
        if not frames:
            raise RuntimeError("ffmpeg produced no frames")
        return frames, 10


# ---- binary package --------------------------------------------------------

def pack(frames, fps):
    """Pack frames into the .pxa wire format the browser parses.

    Header:  magic 'PXA1' | frameCount u16 | fps u16
    Frame:   w u16 | h u16 | palette[512] | indices[w*h]
    All little-endian.
    """
    buf = io.BytesIO()
    buf.write(b"PXA1")
    buf.write(struct.pack("<HH", len(frames), fps))
    for (w, h, palette, indices) in frames:
        buf.write(struct.pack("<HH", w, h))
        buf.write(palette)
        buf.write(indices)
    return buf.getvalue()


# ---- HTTP ------------------------------------------------------------------

class Handler(BaseHTTPRequestHandler):
    def _send(self, code, body=b"", ctype="application/octet-stream"):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Access-Control-Allow-Origin", "*")
        self.end_headers()
        if body:
            self.wfile.write(body)

    def do_GET(self):
        path = self.path.split("?", 1)[0]
        if path == "/":
            path = "/index.html"
        if path == "/caps":
            return self._send(200, json.dumps({
                "ffmpeg": bool(FFMPEG), "maxFrames": MAX_FRAMES,
                "defaultMax": DEFAULT_MAX,
            }).encode(), "application/json")

        # Serve static files from this directory (the webapp).
        safe = os.path.normpath(path).lstrip("/")
        full = os.path.join(HERE, safe)
        if not full.startswith(HERE) or not os.path.isfile(full):
            return self._send(404, b"not found", "text/plain")
        ctype = {
            ".html": "text/html", ".js": "text/javascript",
            ".mjs": "text/javascript", ".css": "text/css",
            ".json": "application/json",
        }.get(os.path.splitext(full)[1], "application/octet-stream")
        with open(full, "rb") as f:
            return self._send(200, f.read(), ctype)

    def do_POST(self):
        if self.path.split("?", 1)[0] != "/process":
            return self._send(404, b"not found", "text/plain")

        length = int(self.headers.get("Content-Length", "0"))
        data = self.rfile.read(length)

        # Query params: ?max=160&name=foo.gif
        from urllib.parse import urlparse, parse_qs
        q = parse_qs(urlparse(self.path).query)
        longest = int(q.get("max", [DEFAULT_MAX])[0])
        name = q.get("name", ["upload"])[0].lower()

        try:
            ext = os.path.splitext(name)[1]
            if ext in (".mp4", ".mov", ".webm", ".avi", ".mkv", ".m4v"):
                frames, fps = decode_video(data, ext, longest)
            else:
                frames, fps = decode_image_or_gif(data, longest)
        except Exception as e:  # noqa: BLE001
            msg = json.dumps({"error": str(e)}).encode()
            return self._send(400, msg, "application/json")

        pkg = pack(frames, fps)
        print(f"[process] {name}: {len(frames)} frame(s) @ {fps}fps, "
              f"{len(pkg)} bytes")
        return self._send(200, pkg)

    def log_message(self, *args):
        pass  # quiet


def main():
    os.chdir(HERE)
    srv = ThreadingHTTPServer(("0.0.0.0", PORT), Handler)
    print(f"Pixie server on http://localhost:{PORT}  (ffmpeg: "
          f"{'yes' if FFMPEG else 'no — images/GIF only'})")
    print(f"Serving {HERE}")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
