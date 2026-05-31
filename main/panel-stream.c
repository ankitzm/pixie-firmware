#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_partition.h"

#include "firefly-cbor.h"
#include "firefly-hollows.h"
#include "firefly-scene.h"

#include "panel-stream.h"

#include "utils.h"


// "Upload-then-play" media panel.
//
// The Python server pre-renders an ENTIRE clip into full 240x240 pal8 frames
// (it does all decode/resize/letterbox/quantize). The browser uploads those
// frames into a flash "media" data partition over BLE (one-time, ~1 min for a
// big clip). The device then plays the loop locally by reading each frame from
// flash into a single 58KB RAM blob and pointing the scene image at it -- so
// playback is smooth (10-20fps, decoupled from the radio) and the device does
// ZERO image processing.
//
// Why this shape (hard device constraints):
//  - ~100KB free heap shared with NimBLE -> only ONE 58KB frame fits in RAM,
//    so a whole animation can't live in RAM; it lives in flash.
//  - Flash WRITES stall the cache (XIP code freezes), so upload and playback
//    are separate phases. Flash READS don't stall, so playback reads are fine.
//  - We use esp_partition_read (not mmap) to dodge the C3 shared-MMU-window
//    limit entirely.

// Full 240x240 pal8 blob: [tag u16=0x0138, w u16, h u16, palette[256] u16,
// pixels[240*240] u8]. = 6 + 512 + 57600 = 58118 bytes. Matches _renderPal8.
#define DISP_W           (240)
#define DISP_H           (240)
#define PAL8_TAG         (0x0138)
#define FRAME_BYTES      (58118)

#define SECTOR           (4096)
#define MAX_CHUNK        (8192)   // bytes per clipChunk write (<= FSP 16KB msg)


typedef enum Phase {
    PhaseIdle = 0,     // waiting for a clip
    PhaseUpload,       // receiving + writing to flash (no playback)
    PhasePlay,         // looping from flash
} Phase;

typedef struct State {
    FfxScene scene;
    FfxNode image;
    FfxNode status;

    // The single display/read buffer (58KB). Freed on Cancel.
    uint8_t *blob;
    bool ready;

    const esp_partition_t *part;   // "media" data partition

    Phase phase;

    // Upload bookkeeping
    uint32_t expectBytes;          // total bytes for the clip
    uint32_t wroteBytes;           // bytes written so far

    // Playback
    uint16_t frameCount;
    uint16_t fps;
    uint16_t frameIdx;
    uint32_t lastFrameTick;
} State;


// 8x8 dark blob shown during upload / on the way out (always-valid static so
// freeing the big blob can't cause a use-after-free during the slide-out).
// _renderPal8 always reads 256 palette entries then pixels, so size it fully.
static const uint16_t blankBlob[3 + 256 + 32] = {
    PAL8_TAG, 8, 8,
    [3] = 0x1082,   // palette[0] = dark slate; rest 0 -> every pixel index 0
};


static void initBlobHeader(uint8_t *buf) {
    uint16_t *h = (uint16_t*)buf;
    h[0] = PAL8_TAG; h[1] = DISP_W; h[2] = DISP_H;
    uint16_t *pal = &h[3];
    for (int i = 0; i < 256; i++) { pal[i] = 0x1082; }
    memset(buf + 6 + 512, 0, DISP_W * DISP_H);
}

static void setStatus(State *state, const char *text) {
    if (state->status) { ffx_sceneLabel_setText(state->status, text); }
}


//////////////////////////
// Replies (numbers only -- appendBoolean crashes the firmware CBOR reader)

static void replyOk1(uint32_t id, const char *k, uint32_t v) {
    uint8_t buf[64];
    FfxCborBuilder r = ffx_cbor_build(buf, sizeof(buf));
    ffx_cbor_appendMap(&r, 2);
    ffx_cbor_appendString(&r, "ok"); ffx_cbor_appendNumber(&r, 1);
    ffx_cbor_appendString(&r, k); ffx_cbor_appendNumber(&r, v);
    ffx_sendReply(id, &r);
}

static void replyCaps(State *state, uint32_t id) {
    uint8_t buf[96];
    FfxCborBuilder r = ffx_cbor_build(buf, sizeof(buf));
    ffx_cbor_appendMap(&r, 5);
    ffx_cbor_appendString(&r, "ok");        ffx_cbor_appendNumber(&r, 1);
    ffx_cbor_appendString(&r, "frameBytes"); ffx_cbor_appendNumber(&r, FRAME_BYTES);
    ffx_cbor_appendString(&r, "partBytes");  ffx_cbor_appendNumber(&r,
      state->part ? state->part->size : 0);
    ffx_cbor_appendString(&r, "chunk");      ffx_cbor_appendNumber(&r, MAX_CHUNK);
    ffx_cbor_appendString(&r, "ready");      ffx_cbor_appendNumber(&r,
      (state->ready && state->part) ? 1 : 0);
    ffx_sendReply(id, &r);
}


//////////////////////////
// Upload protocol

// clipBegin { frames, fps, bytes }
static void onBegin(State *state, uint32_t id, FfxCborCursor p) {
    FfxValueResult frames = ffx_cbor_getValue(ffx_cbor_followKey(p, "frames"));
    FfxValueResult fps = ffx_cbor_getValue(ffx_cbor_followKey(p, "fps"));
    FfxValueResult bytes = ffx_cbor_getValue(ffx_cbor_followKey(p, "bytes"));

    if (frames.error || fps.error || bytes.error || !state->part ||
        frames.value < 1 || frames.value > 1000 ||
        bytes.value != (uint64_t)frames.value * FRAME_BYTES ||
        bytes.value > state->part->size) {
        ffx_sendErrorReply(id, 84, "bad begin");
        return;
    }

    state->phase = PhaseUpload;
    state->expectBytes = (uint32_t)bytes.value;
    state->wroteBytes = 0;
    state->frameCount = (uint16_t)frames.value;
    state->fps = (uint16_t)(fps.value ? fps.value : 10);
    state->frameIdx = 0;

    // Erase the sectors we'll fill (rounded up). One up-front stall.
    size_t eraseLen = (state->expectBytes + SECTOR - 1) & ~(SECTOR - 1);
    setStatus(state, "Uploading 0%");
    esp_err_t err = esp_partition_erase_range(state->part, 0, eraseLen);
    if (err != ESP_OK) {
        state->phase = PhaseIdle;
        ffx_sendErrorReply(id, 0x8f, "erase failed");
        return;
    }

    replyOk1(id, "frames", state->frameCount);
}

// clipChunk { off, data }  -- write a clip byte-range to flash
static void onChunk(State *state, uint32_t id, FfxCborCursor p) {
    FfxValueResult off = ffx_cbor_getValue(ffx_cbor_followKey(p, "off"));
    FfxDataResult data = ffx_cbor_getData(ffx_cbor_followKey(p, "data"));

    if (state->phase != PhaseUpload || off.error || data.error ||
        (off.value & 0x3) || (data.length & 0x3) ||   // 4-byte aligned
        data.length == 0 || data.length > MAX_CHUNK ||
        off.value + data.length > state->part->size) {
        ffx_sendErrorReply(id, 84, "bad chunk");
        return;
    }

    esp_err_t err = esp_partition_write(state->part, (size_t)off.value,
      data.bytes, data.length);
    if (err != ESP_OK) {
        ffx_sendErrorReply(id, 0x8f, "write failed");
        return;
    }

    state->wroteBytes = (uint32_t)off.value + data.length;
    uint32_t pct = state->expectBytes ?
      (state->wroteBytes * 100 / state->expectBytes) : 0;
    char msg[24];
    snprintf(msg, sizeof(msg), "Uploading %lu%%", (unsigned long)pct);
    setStatus(state, msg);

    replyOk1(id, "off", (uint32_t)off.value);
}

// clipPlay { } -- finish upload, start looping from flash
static void onPlay(State *state, uint32_t id, FfxCborCursor p) {
    if (state->phase != PhaseUpload || state->wroteBytes < state->expectBytes) {
        ffx_sendErrorReply(id, 85, "incomplete");
        return;
    }
    // Load the first frame and begin playback.
    esp_partition_read(state->part, 0, state->blob, FRAME_BYTES);
    state->frameIdx = (state->frameCount > 1) ? 1 : 0;
    state->lastFrameTick = ticks();
    state->phase = PhasePlay;
    if (state->status) { ffx_sceneNode_setHidden(state->status, true); }
    replyOk1(id, "frames", state->frameCount);
}

static void onMessage(FfxEvent event, FfxEventProps props, void *_state) {
    State *state = _state;
    uint32_t id = props.message.id;
    const char *method = props.message.method;
    FfxCborCursor params = *props.message.params;

    if (!state->ready || !state->part) {
        ffx_sendErrorReply(id, 50, "no memory/partition");
        return;
    }

    if (strcmp(method, "clipCaps") == 0)       { replyCaps(state, id); }
    else if (strcmp(method, "clipBegin") == 0) { onBegin(state, id, params); }
    else if (strcmp(method, "clipChunk") == 0) { onChunk(state, id, params); }
    else if (strcmp(method, "clipPlay") == 0)  { onPlay(state, id, params); }
    else { ffx_sendErrorReply(id, 1, "unsupported"); }
}


//////////////////////////
// Playback (loops frames from flash into the RAM blob)

static void onRender(FfxEvent event, FfxEventProps props, void *_state) {
    State *state = _state;
    if (state->phase != PhasePlay || !state->blob || state->frameCount == 0) {
        return;
    }

    uint32_t now = ticks();
    uint32_t interval = 1000 / (state->fps ? state->fps : 10);
    if ((now - state->lastFrameTick) < interval) { return; }
    state->lastFrameTick = now;

    // Read the next frame from flash into the display blob. Flash reads don't
    // stall the cache; ~1.5ms for 58KB. Single buffer -> a brief tear is
    // possible at the frame boundary, acceptable at these rates.
    esp_partition_read(state->part, (size_t)state->frameIdx * FRAME_BYTES,
      state->blob, FRAME_BYTES);
    state->frameIdx++;
    if (state->frameIdx >= state->frameCount) { state->frameIdx = 0; }
}


//////////////////////////
// Input

static void onKeys(FfxEvent event, FfxEventProps props, void *_state) {
    State *state = _state;
    if (props.keys.down & FfxKeyCancel) {
        // Clean up RAM on the way out (point 5). Repoint the image at a static
        // blank first so the slide-out animation never reads the freed blob,
        // wait one+ render pass, then free.
        state->phase = PhaseIdle;
        if (state->blob) {
            if (state->image) {
                ffx_sceneImage_setData(state->image, blankBlob, sizeof(blankBlob));
            }
            delay(50);
            heap_caps_free(state->blob);
            state->blob = NULL;
        }
        ffx_popPanel(0);
    }
}


//////////////////////////
// Life-cycle

static int initFunc(FfxScene scene, FfxNode node, void *_state, void *arg) {
    State *state = _state;
    state->scene = scene;
    state->phase = PhaseIdle;

    state->part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "media");

    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    printf("[stream] heap: largestBlock=%u free=%u need=%u part=%s\n",
      (unsigned)largest, (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
      (unsigned)FRAME_BYTES, state->part ? "yes" : "MISSING");

    if (largest >= FRAME_BYTES) {
        state->blob = heap_caps_malloc(FRAME_BYTES, MALLOC_CAP_8BIT);
    }
    state->ready = (state->blob != NULL);

    if (state->ready) {
        initBlobHeader(state->blob);
        state->image = ffx_scene_createImage(scene, (const uint16_t*)state->blob,
          FRAME_BYTES);
        ffx_sceneGroup_appendChild(node, state->image);
    }

    const char *msg = "Stream: ready";
    if (!state->ready) { msg = "Stream: low memory"; }
    else if (!state->part) { msg = "Stream: no media part"; }

    FfxNode label = ffx_scene_createLabel(scene, FfxFontMedium, msg);
    state->status = label;
    ffx_sceneGroup_appendChild(node, label);
    ffx_sceneNode_setPosition(label, ffx_point(120, 120));
    ffx_sceneLabel_setAlign(label, FfxTextAlignMiddle | FfxTextAlignCenter);
    ffx_sceneLabel_setOutlineColor(label, ffx_color_rgb(0, 0, 0));

    ffx_onEvent(FfxEventMessage, onMessage, state);
    ffx_onEvent(FfxEventRenderScene, onRender, state);
    ffx_onEvent(FfxEventKeys, onKeys, state);

    return 0;
}

int pushPanelStream(void) {
    return ffx_pushPanel(initFunc, sizeof(State), FfxPanelStyleSlideLeft, NULL);
}
