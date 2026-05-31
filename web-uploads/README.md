# web-uploads — push photos / GIFs / video to Firefly Pixie

Drop in (almost) any image, GIF, or video. A small local **Python server** does
all the heavy work — decode, resize-to-fit, and adaptive-palette quantize to the
Pixie's native pal8 format. The browser is a dumb pipe: it uploads the raw file,
gets back device-ready frames, and pushes them to the Pixie over Web Bluetooth.
The **device does zero decode/quantize** — it just blits frames to the screen and
nearest-neighbor upscales + letterboxes them to fill 240×240.

```
Browser            Python server (all the work)          Pixie (display only)
───────            ────────────────────────────          ────────────────────
pick file ─raw──▶  Pillow/ffmpeg: decode → resize →
                   adaptive pal8 quantize → .pxa package
       ◀─frames──
push over ─Web Bluetooth (FSP)──────────────────────────▶ upscale + show
```

## Requirements

- **Python 3 with Pillow + numpy.** On macOS the system one already has them:
  `/usr/bin/python3`. No `pip install` needed.
- **Chrome / Edge** for the page (Web Bluetooth). Android Chrome works.
- **Video** (mp4/mov/webm…) additionally needs **ffmpeg** on PATH
  (`brew install ffmpeg`). Photos and GIFs work without it.
- Firmware with the **Stream** panel flashed; device sitting on the Stream screen.

## Run

Start the server with the Python that has Pillow (it also serves the web page):

```sh
/usr/bin/python3 web-uploads/server.py
# -> http://localhost:8000   (set PIXIE_PORT=NNNN to change the port)
```

If port 8000 is busy (e.g. an old `python3 -m http.server`), stop that first or
run `PIXIE_PORT=8011 /usr/bin/python3 web-uploads/server.py`.

Then in Chrome:
1. Open `http://localhost:8000`.
2. Click **Connect to Pixie**, pick "Firefly Pixie" (pair with passkey **123456**
   if asked).
3. On the Pixie: **DOWN → Stream → OK** (screen shows "Stream: waiting…").
4. Drop a photo / GIF / video on the page. The server processes it; the preview
   shows the letterboxed result.
5. Pick a **Quality** (128 smoothest … 240 sharpest) and click **Stream & loop**.

Press the Pixie's **Cancel** button (BTN1) to leave the Stream panel.

## How it performs

- **Photos**: instant and perfectly smooth (one static frame).
- **GIF / video**: each frame is pushed over BLE. Full-frame BLE throughput caps
  animation at roughly **1–2 fps** — that's the radio, not the processing. Lower
  the **Quality** to send fewer bytes per frame for smoother motion. (A future
  upgrade can upload a whole clip to device flash and play it back locally at
  10–20 fps; not in this version.)
- **Compatibility**: any still format Pillow reads (JPEG/PNG/WebP/BMP/TIFF/…),
  animated GIF, and — with ffmpeg — common video. Non-square media is preserved
  at its aspect ratio and letterboxed on a clean dark background by the device.

## Wire format

The server returns a `.pxa` package the browser parses and streams frame-by-frame:

```
header : 'PXA1' | frameCount u16 | fps u16
frame  : w u16 | h u16 | palette[256]×RGB565-LE (512B) | indices[w*h] (1B/px)
```

Each frame maps 1:1 onto the device's pal8 blob. FSP methods used:
`strmCaps` / `strmBegin{seq,w,h,pal}` / `strmRows{seq,y,h,data}` / `strmShow{seq}`
(see `../main/panel-stream.c`). One FSP message in flight at a time; the device
upscales + letterboxes each frame to 240×240.

## Files

- `server.py` — the preprocessing server (Pillow + optional ffmpeg). Serves the
  page and the `/process` endpoint. **This is where all media work happens.**
- `index.html` — UI: drop zone, quality selector, preview, playback.
- `ble.js` — Web Bluetooth + FSP framing (chunking, SHA256, reassembly).
- `cbor.js` — minimal CBOR for the FSP envelope.
- `stream.js` — frame orchestration (begin/rows/show, BUSY retry, pacing).

(The old browser-side GIF decoder and quantizer were removed — the server does
that now, so the page stays tiny and nothing heavy runs on the phone.)
