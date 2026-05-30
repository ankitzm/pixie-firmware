# Firefly Pixie — Architecture & Tinkering Notes

> Reverse-engineered from the firmware + SDK submodules. Hardware: ESP32-C3
> (RISC-V, 160MHz, 400KB RAM, 16MB flash), 240×240 ST7789 IPS (RGB565),
> 4 tactile buttons, 4× WS2812B RGB LEDs, USB-C (USB-Serial-JTAG), BLE (NimBLE).

## The stack at a glance

```
main/                     Your app: panels (screens) + image headers
components/
  firefly-hollows/        Core OS: tasks, event bus, panels, BLE, input, LEDs
  firefly-display/        ST7789 SPI driver (DMA, fragment renderer)
  firefly-scene/          Retained scene graph + scanline rasterizer + image tools
  firefly-ethers/         Crypto (secp256k1, CBOR, SHA256, BIP32) — wallet side
```

### Three FreeRTOS tasks (all pinned to core 0; C3 is single-core)
| Task   | Prio | Job |
|--------|------|-----|
| `io`   | 6    | Display render loop + keypad sampling + LED ticks. Drives everything at 60fps. |
| `ble`  | 5    | NimBLE host + Firefly Serial Protocol (FSP) message reassembly. |
| `prime`| 2    | One-shot: derives a test privkey at boot, then exits. (Needs ECC → secp256k1.) |

The **`io` task is the heartbeat** (`task-io.c:taskIoFunc`): each loop iteration
renders ONE 240×24 fragment; every 10 iterations = one full frame, then it
emits `FfxEventKeys` (on change) and `FfxEventRenderScene`, ticks the LEDs, and
`xTaskDelayUntil`s to hold 60.03fps (clever 16/17ms stagger).

### Event model (`panel.c`)
Panels register callbacks with `ffx_onEvent(EVENT, fn, state)`. Events:
`RenderScene`, `Keys`, `RadioState`, `Focus`, `Message`, `User1/2`.
- Only the **active** (top-of-stack) panel receives events.
- Events are delivered via a **per-panel FreeRTOS queue** → handlers run on the
  `io`/app task, NOT the emitting task. (So BLE messages are handled off the BLE task.)
- `RenderScene` is special: only ONE render handler allowed; its presence
  suppresses... nothing else — it's how panels animate per-frame.

## Display: the framerate ceiling (NOT the bottleneck)

`firefly-display/src/display.c`:
- SPI @ **80MHz**, single data line, DMA, mode 3, no-CS.
- Screen = 10 fragments of 240×24px×2B = 11,520B each. Driver **double-buffers
  fragments**: DMA's fragment N to panel while CPU renders N+1. True overlap.
- Math: 240×240×16b = 921,600 bits ÷ 80e6 ≈ **11.5ms/frame ≈ 87fps** SPI ceiling.
  Panel refresh locked at **60Hz**. → **~60fps is real**; display is not the limit.
- `renderFunc(buffer, y0, ctx)` is a **scanline callback** — the scene graph
  rasterizes each strip on demand. That's why a 400KB-RAM part drives a 112KB
  framebuffer it can't hold whole.

## Scene graph + the CRITICAL image semantics

`firefly-scene/src/node-image.c`:
- `ffx_sceneImage_setData(node, data, len)` **stores the POINTER — it does NOT
  copy** (`img->data = data`). The buffer must stay valid & unchanged until the
  frame finishes rendering. Baked `const` frames are always valid; runtime
  buffers MUST be double-buffered.
- Pointer is snapshotted at `ffx_scene_sequence()` (runs on io task) into the
  render object. sequence/render run on io task; your `setData` runs on app task.
  **Rule: in `onRender`, fill the *other* buffer, then `setData` to it.** (This is
  exactly what panel-gifs.c / panel-gallery.c do — they swap among const frames.)
- **Image formats** (first uint16 = tag, then w, h):
  - `0x04` = **RGB565 opaque**     → 240×240 = 3+240*240 u16 = **115,206 B**
  - `0x05` = RGB565 + 4-bit alpha  → +alpha plane
  - `0x38` = **8-bit palette** (256-entry) → 6 + 512 + 240*240 = **58,118 B (~half!)**
- One full RGB565 frame = **~112KB of 400KB RAM**. You can hold ~2-3 frames in
  RAM (double-buffer a stream) but NOT a whole animation. pal8 nearly doubles
  everything. GIFs are natively ≤256-color → pal8 is the natural wire format.

## BLE = Firefly Serial Protocol (FSP) — a real, working RPC channel

`firefly-hollows/src/task-ble.c` (40KB, fully implemented NimBLE GATT server):
- **Service `0xABF0`** with:
  - **`0xABF1` Content** — write (host→device) + indicate (device→host), encrypted.
  - **`0xABF2` Logger** — notify stream (device→host).
- Plus standard Device Info (`0x180A`) + Battery (`0x180F`) services.
- **Framing**: messages chunked via `CMD_START_MESSAGE`/`CMD_CONTINUE_MESSAGE`
  (≤506B payload/write), reassembled into a buffer up to **16KB**
  (`MAX_MESSAGE_SIZE = 1<<14`), SHA256-checksummed, parsed as **CBOR**.
- **RPC shape**: `{ v:1, id, method:"...", params:{...} }`
  → emitted as `FfxEventMessage` → if active panel has a handler, it's accepted;
  else device auto-replies `{error:{code:2,message:"NOT READY"}}`.
  Reply with `ffx_sendReply(id, cborBuilder)` or `ffx_sendErrorReply(id,...)`.
- Security: bonding + MITM + Secure Connections, passkey hard-coded `123456`,
  `sm_io_cap = NO_IO`.
- **A panel becomes the device's RPC endpoint just by registering
  `ffx_onEvent(FfxEventMessage, handler, state)` while it's on top.**
- **Web Bluetooth (Chrome) speaks this directly** → webapp push is feasible.

### >> The 16KB cap is the key BLE design constraint <<
One RGB565 frame (112KB) needs 8 FSP messages; pal8 (58KB) needs 4. Combined
with realistic C3 BLE goodput (~hundreds of kbit/s, ~1Mbps best case), full-frame
push over BLE is **~1-2 fps = slideshow, not video.** BLE is excellent as a
**control channel** and for **"push a GIF, then play it locally"** — don't
expect live video over it.

## USB-C — NOT wired for data (yet)

- C3 has **USB-Serial-JTAG**, NOT USB-OTG (so: no TinyUSB CDC like S2/S3).
- `sdkconfig`: USB-Serial-JTAG is enabled but used **only as secondary console**
  (`CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG=y`). No data-path driver in firmware.
- To "push from PC over USB" you ADD a `usb_serial_jtag` read loop (a firmware task).
  Throughput ≈ 0.5–1 MB/s → **~8fps RGB565, ~15fps pal8** — the only near-video pipe.
- Correct browser API for the wired path on C3 = **Web Serial**, not WebUSB.

## Camera — there is NO camera peripheral

The ESP32-C3 has no camera interface (no LCD_CAM, no MIPI/DVP). "Livestream a
camera to it" = the **phone/PC is the capture source**, the device is a **display
sink**. Frames come in over BLE (slideshow) or USB (≈video) and land in the scene
image via setData. Reframe accordingly — no on-device capture is possible.

## Input + LEDs

- **Buttons** (`task-io.c`): 4 GPIO, active-low w/ pullups, **10-sample debounce**
  per frame, majority-latched. Mapped: BTN1→Cancel, BTN2→Ok, BTN3→North, BTN4→South.
  Hold North+Cancel 2s = `esp_restart()`.
- **LEDs** (`pixels.h`): 4× WS2812B on `PIN_PIXELS` (9). `pixels_setPixel`,
  `pixels_animatePixel(idx, fn, duration, repeat, arg)` with HSV color ramps,
  ticked once per frame. Rich animation API already there.

## Build reality (this fresh checkout)

1. **Submodules**: `git submodule update --init --recursive` done for display/
   scene/hollows. **`firefly-ethers/third-party/bitcoin-core-secp256k1` FAILED**
   (SSH `git@github.com:` host-key verification). secp256k1 is a HARD dep (its
   `.c` files are in ethers' CMake SRCS; CBOR/SHA256/ECC all live in ethers and
   are used by BLE + the boot prime task). **The project will not link without it.**
   Fix (in-bounds — it's the project's own declared submodule):
   `git config submodule...url` to https, or add github.com to known_hosts.
2. **add-gif.sh tool** (`firefly-scene/tools/lib/test-cli`) is built from TS and
   is NOT checked in. On a fresh tree: `cd components/firefly-scene/tools &&
   npm install && npm run build` (deps gifwrap+jimp are the project's own dev-deps).
3. **Build**: `docker run --rm -v $PWD:/project -w /project -e HOME=/tmp
   espressif/idf idf.py build` (README), or local ESP-IDF 5.4.1 (`. setup.txt`).
4. **Wiring gap**: `main.c` currently only `pushPanelMenu()`. The menu →
   GIFs goes to panel-**gallery** (cycle with N/S). panel-**gifs.c**
   (per-button video select, OK hides menu) exists but is NOT in the menu.

## The 5 creative directions, ranked by effort/feasibility

| Goal | Verdict | Path |
|------|---------|------|
| **Games w/ buttons** | ✅ Proven today | panel-space.c is Space Invaders. Copy the panel pattern: state struct, `onKeys`, `onRender`, scene nodes. Lowest risk. |
| **Play video (local)** | ✅ Display-bound ~60fps | Today = frames baked as C arrays (add-gif.sh). Scales to flash size only. Better: store pal8 frames in a flash partition, stream from flash. |
| **Push GIF/video from phone/webapp (BLE)** | ✅ Slideshow / push-then-play | FSP RPC already built. Add a panel with `FfxEventMessage` handler + a method like `setFrame`/`loadGif`. Web Bluetooth on `0xABF0`. ~1-2fps full-frame live; great for "push a GIF then loop it locally." |
| **Push from PC (USB)** | ⚠️ Needs firmware work | Add a `usb_serial_jtag` reader task. ~8fps RGB565 / ~15fps pal8. Web Serial on the browser side. The only near-video transport. |
| **Camera livestream** | ⚠️ Reframe | No camera HW. Phone captures → downscales to 240×240 pal8 → streams in (USB≈video, BLE=slideshow). Device is a sink. |

### Recommended first build target
**A "remote frame" panel**: registers `FfxEventMessage`, accepts a pal8 240×240
frame split across FSP chunks into buffer A/B, swaps in `onRender`, `setData`s the
filled buffer. Pair with a tiny Web Bluetooth page (drag a GIF → quantize to pal8
client-side → push frames). This exercises the whole pipeline and is the seed for
both the BLE and (later) USB paths.
