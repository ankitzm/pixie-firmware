#!/usr/bin/env python3
"""
Firefly Pixie media preprocessing server.

Does ALL the heavy lifting off-device so the Pixie only inflates-and-blits:
resize/letterbox to 240x240, lift contrast/saturation for the panel, quantize
every frame against ONE shared 256-color palette, then DEFLATE each frame and
pack the clip into a PXD2 package (see pxd.py) the browser uploads to flash.

- Images & GIFs: decoded fully here with Pillow.
- Video: the BROWSER decodes frames with its built-in codecs (no ffmpeg) and
  POSTs raw RGB to ?mode=frames; we quantize + compress. Keeps the server
  portable -- Pillow is the only hard dependency, no machine-specific ffmpeg.

Run with a python3 that has Pillow (macOS system python3 already does):
    /usr/bin/python3 web-uploads/server.py
then open http://localhost:8000   (PIXIE_PORT=NNNN to change port)
"""

import io
import os
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs

try:
    from PIL import Image, ImageSequence
except ImportError:
    sys.exit("Pillow not found. Run with a python3 that has Pillow, e.g.\n"
             "  /usr/bin/python3 web-uploads/server.py")

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import pxd  # the device-native PXD2 codec (global palette + per-frame DEFLATE)

HERE = os.path.dirname(os.path.abspath(__file__))
PORT = int(os.environ.get("PIXIE_PORT", "8000"))

DISP = pxd.DISP                     # 240
# Frames are variable-size now (DEFLATE), so the cap is a BYTE budget, not a
# frame count. Default to a value safely under the device media partition; the
# browser passes the real partBytes (from clipCaps) as ?budget=.
DEFAULT_BUDGET = 7 * 1024 * 1024
MAX_FRAMES = 1000                  # sanity cap (RAM directory ~4KB on device)


# ---- decoders: produce a list of source RGB frames + fps --------------------

def frames_from_image_or_gif(data):
    img = Image.open(io.BytesIO(data))
    frames, fps = [], 10
    if getattr(img, "is_animated", False):
        durations = []
        for fr in ImageSequence.Iterator(img):
            frames.append(fr.convert("RGB"))
            durations.append(fr.info.get("duration", 100) or 100)
            if len(frames) >= MAX_FRAMES:
                break
        avg_ms = sum(durations) / len(durations) if durations else 100
        fps = max(1, min(30, round(1000 / avg_ms)))
    else:
        frames.append(img.convert("RGB"))
    return frames, fps


def frames_from_raw_rgb(body, count, w, h):
    """Video: browser already decoded + letterboxed each frame to w x h RGB."""
    stride = w * h * 3
    if len(body) < count * stride:
        raise RuntimeError("frame payload too short")
    out = []
    for i in range(min(count, MAX_FRAMES)):
        out.append(Image.frombytes("RGB", (w, h), body[i * stride:(i + 1) * stride]))
    return out


# ---- pack to PXD2, fitting a byte budget ------------------------------------

def decimate(frames, fps, keep):
    """Evenly drop to `keep` frames; scale fps so wall-clock duration holds."""
    n = len(frames)
    if keep >= n:
        return frames, fps
    picked = [frames[(i * n) // keep] for i in range(keep)]
    return picked, max(1, min(30, round(fps * keep / n)))


def build_package(frames, fps, cap_frames, budget):
    """Encode to PXD2, shrinking the frame count until it fits `budget`."""
    if cap_frames and len(frames) > cap_frames:
        frames, fps = decimate(frames, fps, cap_frames)

    pkg, _, _ = pxd.encode_rgb_clip(frames, fps)
    # If it overflows the device partition, drop frames and re-encode. A few
    # iterations converge; re-encode rebuilds the (cheap) palette each time.
    while len(pkg) > budget and len(frames) > 8:
        keep = max(8, int(len(frames) * budget / len(pkg) * 0.95))
        if keep >= len(frames):
            keep = len(frames) - 1
        frames, fps = decimate(frames, fps, keep)
        pkg, _, _ = pxd.encode_rgb_clip(frames, fps)
    return pkg, len(frames), fps


# ---- HTTP -------------------------------------------------------------------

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
                "disp": DISP, "format": "PXD2", "maxFrames": MAX_FRAMES,
            }).encode(), "application/json")

        if path == "/ports":
            import fsp_serial
            return self._send(200, json.dumps(
                {"ports": fsp_serial.list_serial_ports()}).encode(),
                "application/json")

        if path == "/usbcheck":
            # Open the serial port and query clipCaps, so the page can confirm the
            # Pixie is on the Stream panel before uploading. Server owns the port.
            import fsp_serial
            port = parse_qs(urlparse(self.path).query).get("port", [""])[0]
            try:
                conn = fsp_serial.SerialFsp(port)
                try:
                    caps = conn.call("clipCaps", {})
                finally:
                    conn.close()
                return self._send(200, json.dumps({"ok": True, "caps": caps})
                                  .encode(), "application/json")
            except Exception as e:  # noqa: BLE001
                return self._send(200, json.dumps({"ok": False, "error": str(e)})
                                  .encode(), "application/json")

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
        path = self.path.split("?", 1)[0]
        if path == "/upload":
            return self._handle_upload()
        if path != "/process":
            return self._send(404, b"not found", "text/plain")

        length = int(self.headers.get("Content-Length", "0"))
        data = self.rfile.read(length)

        q = parse_qs(urlparse(self.path).query)
        mode = q.get("mode", ["file"])[0]
        name = q.get("name", ["upload"])[0]
        budget = max(1 << 16, int(q.get("budget", [str(DEFAULT_BUDGET)])[0]))
        # "max" stays as an optional upper bound on frame count (quality/length).
        cap = int(q.get("max", ["0"])[0]) or MAX_FRAMES
        cap = max(1, min(MAX_FRAMES, cap))

        try:
            if mode == "frames":
                count = int(q.get("count", ["0"])[0])
                fps = max(1, min(30, int(q.get("fps", ["10"])[0])))
                w = int(q.get("w", [str(DISP)])[0])
                h = int(q.get("h", [str(DISP)])[0])
                frames = frames_from_raw_rgb(data, count, w, h)
            else:
                frames, fps = frames_from_image_or_gif(data)

            pkg, nframes, fps = build_package(frames, fps, cap, budget)
        except Exception as e:  # noqa: BLE001
            return self._send(400, json.dumps({"error": str(e)}).encode(),
                              "application/json")

        print(f"[process] {name} ({mode}): {nframes} frame(s) @ {fps}fps, "
              f"{len(pkg)/1048576:.2f}MB  (budget {budget/1048576:.1f}MB)")
        return self._send(200, pkg)

    def _handle_upload(self):
        """POST the .pxd body; we push it to the device over serial (~50x faster
        than the browser's Web Serial) and STREAM progress back as text lines:
        'P done total', then 'DONE secs' or 'ERR msg'."""
        import fsp_serial
        q = parse_qs(urlparse(self.path).query)
        port = q.get("port", [""])[0]
        frames = int(q.get("frames", ["0"])[0])
        fps = max(1, min(30, int(q.get("fps", ["10"])[0])))
        length = int(self.headers.get("Content-Length", "0"))
        pxd = self.rfile.read(length)

        self.send_response(200)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Cache-Control", "no-cache")
        self.send_header("Access-Control-Allow-Origin", "*")
        self.end_headers()

        def emit(line):
            try:
                self.wfile.write((line + "\n").encode()); self.wfile.flush()
            except Exception:
                pass

        import time as _t
        t0 = _t.time()
        try:
            fsp_serial.upload_pxd(port, pxd, frames, fps,
                                  progress=lambda d, tot: emit(f"P {d} {tot}"))
            secs = _t.time() - t0
            kbps = (len(pxd) / 1024) / secs if secs else 0
            print(f"[upload] {len(pxd)/1048576:.2f}MB in {secs:.1f}s "
                  f"({kbps:.0f} KB/s) over {port}")
            emit(f"DONE {secs:.1f} {kbps:.0f}")
        except Exception as e:  # noqa: BLE001
            emit(f"ERR {e}")

    def log_message(self, *args):
        pass  # quiet


def main():
    os.chdir(HERE)
    srv = ThreadingHTTPServer(("0.0.0.0", PORT), Handler)
    url = f"http://localhost:{PORT}"
    print("")
    print("  Firefly Pixie media server  (Pillow only, no ffmpeg)")
    print(f"  Open:  {url}   in Chrome or Edge")
    print("")
    print("  Then in the page:")
    print("    1. Connect to the Pixie:")
    print("         USB  - wired, uploads in seconds (desktop Chrome/Edge)")
    print("         BLE  - wireless, phone or desktop (pair with 123456)")
    print("    2. On the Pixie: press down to Stream, then OK")
    print("    3. Drop a photo / GIF / video, then Upload & play")
    print("")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
