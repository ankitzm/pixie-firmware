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

HERE = os.path.dirname(os.path.abspath(__file__))
PORT = int(os.environ.get("PIXIE_PORT", "8000"))

# Device screen is 240x240. We pre-render FULL 240x240 letterboxed frames so
# the device does zero scaling -- it just stores them in flash and blits them.
DISP = 240
FRAME_BYTES = 6 + 512 + DISP * DISP   # tag,w,h + palette[256] + pixels = 58118

# Device media partition is ~7.9MB -> ~135 full frames. Cap below that.
MAX_FRAMES = 120

# Background for letterbox bars (dark slate, matches the device).
BG = (0x10, 0x18, 0x20)

FFMPEG = shutil.which("ffmpeg")


# ---- pal8 conversion -------------------------------------------------------

def letterbox_240(rgb_img):
    """Scale an RGB image to fit inside 240x240 preserving aspect, centered on
    the background color. Returns a 240x240 RGB image."""
    w, h = rgb_img.width, rgb_img.height
    scale = min(DISP / w, DISP / h)
    nw, nh = max(1, round(w * scale)), max(1, round(h * scale))
    scaled = rgb_img.resize((nw, nh), Image.LANCZOS)
    canvas = Image.new("RGB", (DISP, DISP), BG)
    canvas.paste(scaled, ((DISP - nw) // 2, (DISP - nh) // 2))
    return canvas


def frame_blob(rgb_img):
    """RGB image -> a complete 58118-byte device pal8 blob:
    [tag u16, w=240, h=240, palette[256] u16 LE, pixels[240*240] u8].
    The device blits this directly -- no scaling on-device."""
    canvas = letterbox_240(rgb_img)
    pal_img = canvas.quantize(colors=256, method=Image.MEDIANCUT, dither=Image.NONE)
    indices = pal_img.tobytes()  # 240*240 bytes

    pal = pal_img.getpalette() or []
    pal = pal[: 256 * 3] + [0] * (256 * 3 - len(pal))

    out = bytearray(FRAME_BYTES)
    struct.pack_into("<HHH", out, 0, 0x0138, DISP, DISP)  # tag, w, h
    for i in range(256):
        r, g, b = pal[i * 3], pal[i * 3 + 1], pal[i * 3 + 2]
        c = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
        struct.pack_into("<H", out, 6 + i * 2, c)
    out[6 + 512: 6 + 512 + len(indices)] = indices
    return bytes(out)


# ---- decoders --------------------------------------------------------------

def decode_image_or_gif(data, _longest):
    """Return a list of 58118-byte frame blobs + fps."""
    img = Image.open(io.BytesIO(data))
    frames = []
    fps = 10

    if getattr(img, "is_animated", False):
        durations = []
        for frame in ImageSequence.Iterator(img):
            frames.append(frame_blob(frame.convert("RGB")))
            durations.append(frame.info.get("duration", 100) or 100)
            if len(frames) >= MAX_FRAMES:
                break
        avg_ms = sum(durations) / len(durations) if durations else 100
        fps = max(1, min(30, round(1000 / avg_ms)))
    else:
        frames.append(frame_blob(img.convert("RGB")))

    return frames, fps


def decode_video(data, suffix, _longest):
    """Use ffmpeg to extract frames (capped), then build frame blobs."""
    if not FFMPEG:
        raise RuntimeError("video needs ffmpeg (brew install ffmpeg)")

    with tempfile.TemporaryDirectory() as td:
        inp = os.path.join(td, "in" + suffix)
        with open(inp, "wb") as f:
            f.write(data)
        out = os.path.join(td, "f%04d.png")
        subprocess.run(
            [FFMPEG, "-i", inp, "-vf", "fps=10", "-frames:v", str(MAX_FRAMES),
             "-y", out],
            check=True, capture_output=True,
        )
        frames = []
        for name in sorted(os.listdir(td)):
            if name.endswith(".png"):
                with Image.open(os.path.join(td, name)) as im:
                    frames.append(frame_blob(im.convert("RGB")))
        if not frames:
            raise RuntimeError("ffmpeg produced no frames")
        return frames, 10


# ---- binary package --------------------------------------------------------

def pack(frames, fps):
    """Pack into the .pxc package the browser uploads to device flash.

    Header:  magic 'PXC1' | frameCount u16 | fps u16 | frameBytes u32
    Body:    frameCount * frameBytes  (each = a complete 240x240 pal8 blob)
    All little-endian. The body is exactly what gets written to flash; the
    device reads frame i at offset i*frameBytes.
    """
    buf = io.BytesIO()
    buf.write(b"PXC1")
    buf.write(struct.pack("<HHI", len(frames), fps, FRAME_BYTES))
    for blob in frames:
        assert len(blob) == FRAME_BYTES
        buf.write(blob)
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
                "frameBytes": FRAME_BYTES,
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

        # Query params: ?max=<frame cap>&name=foo.gif
        from urllib.parse import urlparse, parse_qs
        q = parse_qs(urlparse(self.path).query)
        cap = max(1, min(MAX_FRAMES, int(q.get("max", [MAX_FRAMES])[0])))
        name = q.get("name", ["upload"])[0].lower()

        try:
            ext = os.path.splitext(name)[1]
            if ext in (".mp4", ".mov", ".webm", ".avi", ".mkv", ".m4v"):
                frames, fps = decode_video(data, ext, 0)
            else:
                frames, fps = decode_image_or_gif(data, 0)
        except Exception as e:  # noqa: BLE001
            msg = json.dumps({"error": str(e)}).encode()
            return self._send(400, msg, "application/json")

        # Cap frame count (evenly decimate) to bound upload size/time.
        if len(frames) > cap:
            step = len(frames) / cap
            frames = [frames[int(i * step)] for i in range(cap)]

        pkg = pack(frames, fps)
        print(f"[process] {name}: {len(frames)} frame(s) @ {fps}fps, "
              f"{len(pkg)} bytes ({len(pkg)/1048576:.2f}MB)")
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
