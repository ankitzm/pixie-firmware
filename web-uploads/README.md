# web-uploads — push GIFs / video to Firefly Pixie over BLE

A static web page that streams 240×240 frames to the Pixie's **Stream** panel
over Bluetooth using the device's Firefly Serial Protocol (FSP). Drop in a GIF or
a video, the page decodes + quantizes each frame to the device's native **pal8**
format and pushes it; the device displays it live.

## Requirements

- **Chrome or Edge** (desktop or Android). Web Bluetooth is not in Safari/Firefox.
- Served over **https:// or http://localhost** (Web Bluetooth requires a secure
  context). Opening the file directly (`file://`) will not work.
- Firmware built with the **Stream** panel (this repo) flashed to the device, and
  the device sitting on the **Stream** menu item (it must be the active panel to
  receive messages).

## Run it

```sh
cd web-uploads
python3 -m http.server 8000
# open http://localhost:8000 in Chrome
```

1. Click **Connect to Pixie**, pick "Firefly Pixie", and when prompted enter the
   pairing passkey **123456**.
2. Drop a GIF or video onto the page (or click to choose).
3. Click **Stream & loop**. The device shows the frames; **Stop** halts.

On the device, press the **Cancel** button (BTN1) to leave the Stream panel.

## How it works

- **Display is not the bottleneck — BLE is.** Expect roughly **1–2 fps** for
  full-frame streaming. That's the radio, not the code: one 240×240 pal8 frame is
  ~58 KB and BLE goodput on the ESP32-C3 is in the low hundreds of kbit/s. GIFs
  loop fine (the browser re-sends frames); video is "live-ish", paced by the device.
- **Frame format (pal8):** 256-entry RGB565 palette + 1 byte/pixel index. This is
  half the size of RGB565 and is the GIF's native form. The device blob is
  `[tag=0x0138, w, h, palette[256], pixels[240*240]]` (see `main/panel-stream.c`).
- **Transport (FSP):** each RPC is `{v:1, id, method, params}` encoded as CBOR,
  prefixed with a 32-byte SHA256, and sent in ≤506-byte chunks
  (`CMD_START_MESSAGE` / `CMD_CONTINUE_MESSAGE`). One message in flight at a time.
  Mirrors `components/firefly-hollows/src/task-ble.c`.

### Protocol (methods the Stream panel implements)

| Method      | params                              | reply                              |
|-------------|-------------------------------------|------------------------------------|
| `strmCaps`  | `{}`                                | `{ok, w, h, fmt, maxRows, ready}`  |
| `strmBegin` | `{seq, pal:<512 bytes>}`            | `{ok, seq}` (or BUSY 0x91)         |
| `strmRows`  | `{seq, y, h, data:<h*240 bytes>}`   | `{ok, y}`                          |
| `strmShow`  | `{seq}`                             | `{ok, seq}` (or err "incomplete")  |

A frame = `strmBegin` (palette) → 5× `strmRows` (48-row strips) → `strmShow`.

## Files

- `index.html` — UI, drop zone, preview canvas, playback control.
- `ble.js` — Web Bluetooth + FSP framing (chunking, SHA256, reassembly).
- `cbor.js` — minimal CBOR encode/decode for the FSP envelope.
- `encode.js` — RGBA → pal8 (median-cut quantizer) + 240×240 cover-fit.
- `stream.js` — frame orchestration (begin/rows/show, BUSY retry, pacing).
- `vendor/` — pinned, self-contained build of
  [`gifuct-js`](https://github.com/matt-way/gifuct-js) (MIT) for GIF decoding,
  with its `js-binary-schema-parser` dependency inlined locally. No CDN at runtime,
  no system installs.

## Notes / limits

- The device must be the **active panel** (on the Stream screen) to accept frames;
  otherwise FSP returns "NOT READY".
- Streaming uses RAM double-buffering on the device (no flash writes) — nothing is
  stored; disconnecting stops playback. This is intentional: the C3 stalls display
  reads while writing flash, so live streaming and flash storage are exclusive modes.
- The quantizer is a straightforward median-cut; quality is fine for GIFs/video at
  this size. Per-frame quantization is the main CPU cost in the browser.
