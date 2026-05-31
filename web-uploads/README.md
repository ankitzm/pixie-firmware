# web-uploads — push photos / GIFs / video to Firefly Pixie

Drop in (almost) any image, GIF, or video. A small local **Python server** does
all the heavy work — decode, resize, letterbox, and adaptive-palette quantize
every frame into the Pixie's exact 240×240 pal8 format. The browser is a dumb
pipe: it uploads the raw file, gets back a device-ready package, and **uploads
the whole clip into the Pixie's flash over Bluetooth**. The device then **plays
the loop locally from flash** — smooth (10–20fps), not bottlenecked by the radio.
The device does zero decode/quantize/scale.

```text
Browser          Python server (all the work)        Pixie
───────          ────────────────────────────        ─────
pick file ─raw─▶ Pillow/ffmpeg: decode → letterbox →
                 quantize → full 240×240 frames (.pxc)
       ◀─pkg────
upload ──Web Bluetooth, into flash──────────────────▶ erase + write flash
                                                       (1-time, ~1 min/clip)
                                          then ───────▶ loop from flash, smooth
```

Why upload-then-play: a whole animation can't fit the Pixie's ~100KB RAM, so the
clip lives in flash and plays back locally. Photos are instant; GIF/video play
smoothly after a one-time upload (vs. the old ~1–2fps live BLE streaming).

## Requirements

- **Python 3 with Pillow.** On macOS the system one already has it:
  `/usr/bin/python3`. **No installs, no ffmpeg** — runs as-is on any machine.
- **Chrome / Edge** for the page (Web Bluetooth + built-in video codecs).
- Firmware with the **Stream** panel flashed; device sitting on the Stream screen.

Video needs no server-side codec: the **browser** decodes video frames with its
built-in codecs and sends them to the server, which only quantizes. So the
server depends on Pillow alone and is fully portable.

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
3. On the Pixie: **DOWN → Stream → OK** (screen shows "Stream: ready").
4. Drop a photo / GIF / video on the page. The server processes it; the preview
   shows the first frame.
5. Pick **Max frames** (fewer = faster upload) and click **Upload & play**. Watch
   the upload %; when it finishes the Pixie loops the clip locally.

Press the Pixie's **Cancel** button (BTN1) to leave — this frees the device's
frame RAM.

## How it performs

- **Photos**: one frame; uploads in a second, shows instantly.
- **GIF / video**: a one-time upload (~30–60 KB/s over BLE — a 120-frame clip ≈
  7MB ≈ 2–4 min, watch the % bar), then **smooth local playback at the clip's
  fps**. The phone can disconnect after upload.
- **Video length**: frames are full 240×240 (~58KB) and flash holds **143 max**,
  so length trades off against smoothness: ~10s → ~14fps, ~20s → ~7fps,
  ~30s → ~5fps, ~40s → ~3.5fps. The browser samples frames evenly across the
  clip and sets fps = frames ÷ duration, so playback runs at correct speed.
- **Max frames**: caps upload size (the server evenly decimates and lowers fps to
  keep the same duration). Fewer frames = faster upload, choppier motion.
- **Compatibility**: any still Pillow reads (JPEG/PNG/WebP/BMP/TIFF/…), animated
  GIF, and any video the browser can play (MP4/MOV/WebM…). Non-square media keeps
  its aspect ratio, letterboxed on a clean dark background.

## Wire format + protocol

The server returns a `.pxc` package = header + the raw concatenation of full
240×240 pal8 frames (each is a complete device blob), which is exactly what gets
written to device flash:

```text
header : 'PXC1' | frameCount u16 | fps u16 | frameBytes u32 (=58118)
body   : frameCount × [ tag 0x0138 | w=240 | h=240 | palette[256] RGB565-LE | pixels[240×240] ]
```

The browser uploads `body` into the device `media` flash partition, then plays:

| Method | params | device action |
|---|---|---|
| `clipCaps`  | — | `{ok, frameBytes, partBytes, chunk, ready}` |
| `clipBegin` | `{frames, fps, bytes}` | validate; **erase** flash region |
| `clipChunk` | `{off, data ≤8KB (4-byte aligned)}` | write to flash @off |
| `clipPlay`  | — | loop: read frame i from flash → 58KB RAM blob → display |

One FSP message in flight. Flash *writes* stall the cache (display freezes during
upload — that's the % screen); flash *reads* don't, so playback is smooth.

## Files

- `server.py` — preprocessing server (Pillow + optional ffmpeg). Serves the page
  and `/process`. **All media work happens here.**
- `index.html` — UI: drop zone, max-frames, preview, upload progress.
- `ble.js` — Web Bluetooth + FSP framing (chunking, SHA256, reassembly).
- `cbor.js` — minimal CBOR for the FSP envelope.
- `stream.js` — `Uploader` (clipBegin/Chunk/Play) + `.pxc` parser.

## Device note

This firmware adds a `media` data partition (see `../partitions.csv`), so the
device needs a **full erase + reflash once** to pick up the new layout:

```sh
~/Library/Python/3.9/bin/esptool.py --chip esp32c3 -p /dev/cu.usbmodemXXXX erase-flash
~/Library/Python/3.9/bin/esptool.py --chip esp32c3 -p /dev/cu.usbmodemXXXX -b 460800 \
  --before default_reset --after hard_reset write_flash --flash_mode dio --flash_size 16MB --flash_freq 80m \
  0x0 build/bootloader/bootloader.bin 0x8000 build/partition_table/partition-table.bin 0x10000 build/pixie.bin
```
