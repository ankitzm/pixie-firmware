#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"

#include "firefly-cbor.h"
#include "firefly-hollows.h"
#include "firefly-scene.h"

#include "panel-stream.h"

#include "utils.h"


// pal8 frame blob layout (matches the scene image renderer; see
// components/firefly-scene/src/node-image.c _renderPal8):
//
//   offset 0   : uint16 tag       (0x0138; low byte 0x38 selects pal8)
//   offset 2   : uint16 width     (240)
//   offset 4   : uint16 height    (240)
//   offset 6   : uint16 palette[256]   (RGB565, little-endian; 512 bytes)
//   offset 518 : uint8  pixels[240*240]  (57600 bytes)
//
// The display blob is always 240x240. The browser streams frames at the
// media's native (often smaller, non-square) resolution; the device
// nearest-neighbor upscales each frame to fit inside 240x240 with the
// correct aspect ratio (letterbox bars filled with the background color).
// Smaller stream resolution => fewer bytes over BLE => smoother playback.

#define DISP_W             (240)
#define DISP_H             (240)
#define PAL8_TAG           (0x0138)

#define HEADER_BYTES       (6)
#define PALETTE_BYTES      (512)
#define PIXELS_OFFSET      (HEADER_BYTES + PALETTE_BYTES)   // 518
#define PIXELS_BYTES       (DISP_W * DISP_H)                // 57600
#define FRAME_BYTES        (PIXELS_OFFSET + PIXELS_BYTES)   // 58118

// Background palette index (filled with the clean bg color in initBlob).
#define BG_INDEX           (0)

// Max content frame dimensions we accept (keeps strip sizes sane; the wire
// strip is contentW bytes/row, well under the 16KB FSP message cap).
#define MAX_CONTENT_DIM    (240)
#define MAX_STRIP_ROWS     (120)


typedef struct State {
    FfxScene scene;
    FfxNode image;

    // Single 240x240 display blob (no double-buffer: holding two 240x240
    // pal8 frames is 116KB and won't fit beside NimBLE on this ~100KB heap).
    // Strips are upscaled directly into this blob as they arrive (a brief
    // top-to-bottom "wipe" per frame, invisible at the ~1-2fps BLE rate).
    uint8_t *blob;

    // Current frame's content geometry + computed letterbox fit
    uint32_t curSeq;
    int contentW, contentH;          // source frame size from strmBegin
    int fitW, fitH, offX, offY;      // scaled dest rect inside 240x240
    uint16_t rowsGot;                // content rows received this frame

    bool ready;
    FfxNode status;
} State;


// Compute the letterbox fit: uniform scale of (w x h) to fit inside 240x240,
// centered. Verified against host tests (square/landscape/portrait/degenerate).
static void computeFit(State *state, int w, int h) {
    // scale = min(240/w, 240/h); pick dest dims by rounding.
    // Use integer math: compare 240*h vs 240*w to choose limiting axis.
    int fitW, fitH;
    if ((long)DISP_W * h <= (long)DISP_H * w) {
        // width-limited
        fitW = DISP_W;
        fitH = (int)(((long)h * DISP_W + w / 2) / w);
    } else {
        // height-limited
        fitH = DISP_H;
        fitW = (int)(((long)w * DISP_H + h / 2) / h);
    }
    if (fitW < 1) { fitW = 1; }
    if (fitH < 1) { fitH = 1; }
    if (fitW > DISP_W) { fitW = DISP_W; }
    if (fitH > DISP_H) { fitH = DISP_H; }
    state->fitW = fitW;
    state->fitH = fitH;
    state->offX = (DISP_W - fitW) / 2;
    state->offY = (DISP_H - fitH) / 2;
}

// Write the pal8 header, palette, and clear the whole frame to the background.
static void initBlob(uint8_t *buf) {
    uint16_t *hdr = (uint16_t*)buf;
    hdr[0] = PAL8_TAG;
    hdr[1] = DISP_W;
    hdr[2] = DISP_H;

    // Default palette: index 0 = clean dark background; the rest gray-ish
    // until the first real palette arrives. Browser overwrites all 256 on
    // strmBegin.
    uint16_t *pal = &hdr[3];
    pal[BG_INDEX] = 0x10a2;  // a soft dark slate (RGB565 ~ #101820)
    for (int i = 1; i < 256; i++) { pal[i] = 0x10a2; }

    memset(buf + PIXELS_OFFSET, BG_INDEX, PIXELS_BYTES);
}

// Clear the whole display area to the background index (called per frame so
// letterbox bars and any shrinking content area stay clean).
static void clearToBackground(State *state) {
    memset(state->blob + PIXELS_OFFSET, BG_INDEX, PIXELS_BYTES);
}


//////////////////////////
// Reply helpers
//
// Replies use numbers (1/0) for booleans, NOT ffx_cbor_appendBoolean: the
// firmware's CBOR reader leaves info.data == NULL for booleans, and
// ffx_cbor_dump() (run on every reply in sendMessage) then trips
// assert(info.data != NULL) and panics. Numbers walk fine.

static void replyOk1(uint32_t id, const char *k, uint32_t v) {
    uint8_t buf[64];
    FfxCborBuilder reply = ffx_cbor_build(buf, sizeof(buf));
    ffx_cbor_appendMap(&reply, 2);
    ffx_cbor_appendString(&reply, "ok");
    ffx_cbor_appendNumber(&reply, 1);
    ffx_cbor_appendString(&reply, k);
    ffx_cbor_appendNumber(&reply, v);
    ffx_sendReply(id, &reply);
}

static void replyCaps(State *state, uint32_t id) {
    uint8_t buf[96];
    FfxCborBuilder reply = ffx_cbor_build(buf, sizeof(buf));
    ffx_cbor_appendMap(&reply, 6);
    ffx_cbor_appendString(&reply, "ok");
    ffx_cbor_appendNumber(&reply, 1);
    ffx_cbor_appendString(&reply, "w");
    ffx_cbor_appendNumber(&reply, DISP_W);
    ffx_cbor_appendString(&reply, "h");
    ffx_cbor_appendNumber(&reply, DISP_H);
    ffx_cbor_appendString(&reply, "maxDim");
    ffx_cbor_appendNumber(&reply, MAX_CONTENT_DIM);
    ffx_cbor_appendString(&reply, "maxRows");
    ffx_cbor_appendNumber(&reply, MAX_STRIP_ROWS);
    ffx_cbor_appendString(&reply, "ready");
    ffx_cbor_appendNumber(&reply, state->ready ? 1 : 0);
    ffx_sendReply(id, &reply);
}


//////////////////////////
// Message dispatch

// strmBegin { seq, w, h, pal:<512 bytes> }
static void onBegin(State *state, uint32_t id, FfxCborCursor params) {
    FfxValueResult seq = ffx_cbor_getValue(ffx_cbor_followKey(params, "seq"));
    FfxValueResult w = ffx_cbor_getValue(ffx_cbor_followKey(params, "w"));
    FfxValueResult h = ffx_cbor_getValue(ffx_cbor_followKey(params, "h"));
    FfxDataResult pal = ffx_cbor_getData(ffx_cbor_followKey(params, "pal"));

    if (seq.error || w.error || h.error || pal.error ||
        pal.length != PALETTE_BYTES ||
        w.value < 1 || w.value > MAX_CONTENT_DIM ||
        h.value < 1 || h.value > MAX_CONTENT_DIM) {
        ffx_sendErrorReply(id, 84, "bad begin");
        return;
    }

    // Install the new palette into the blob header.
    memcpy(state->blob + HEADER_BYTES, pal.bytes, PALETTE_BYTES);

    int newW = (int)w.value, newH = (int)h.value;
    bool geometryChanged = (newW != state->contentW || newH != state->contentH);

    state->curSeq = (uint32_t)seq.value;
    state->contentW = newW;
    state->contentH = newH;
    state->rowsGot = 0;
    computeFit(state, newW, newH);

    // Only clear when the fit geometry changes (first frame, or aspect/size
    // change). Otherwise the content area fully overwrites itself each frame
    // and the letterbox bars are already clean -- so we avoid flashing the
    // whole screen to background on every frame.
    if (geometryChanged) { clearToBackground(state); }

    replyOk1(id, "seq", state->curSeq);
}

// strmRows { seq, y, h, data:<h*contentW bytes> }
// Upscale this content strip's rows directly into the display blob.
static void onRows(State *state, uint32_t id, FfxCborCursor params) {
    FfxValueResult seq = ffx_cbor_getValue(ffx_cbor_followKey(params, "seq"));
    FfxValueResult y = ffx_cbor_getValue(ffx_cbor_followKey(params, "y"));
    FfxValueResult h = ffx_cbor_getValue(ffx_cbor_followKey(params, "h"));
    FfxDataResult data = ffx_cbor_getData(ffx_cbor_followKey(params, "data"));

    if (seq.error || y.error || h.error || data.error) {
        ffx_sendErrorReply(id, 84, "bad rows");
        return;
    }

    int cW = state->contentW, cH = state->contentH;

    if ((uint32_t)seq.value != state->curSeq ||
        h.value == 0 || h.value > MAX_STRIP_ROWS ||
        (int)(y.value + h.value) > cH ||
        data.length != h.value * (size_t)cW) {
        ffx_sendErrorReply(id, 85, "reject rows");
        return;
    }

    const uint8_t *src = data.bytes;          // h.value rows of cW bytes
    int srcY0 = (int)y.value;
    int srcRows = (int)h.value;

    // Destination rows that map to this content-row range. A dest row dy
    // (0..fitH-1) samples content row sy = dy*cH/fitH. We render every dest
    // row whose sy falls within [srcY0, srcY0+srcRows).
    int fitW = state->fitW, fitH = state->fitH;
    int oX = state->offX, oY = state->offY;
    uint8_t *blobPx = state->blob + PIXELS_OFFSET;

    for (int dy = 0; dy < fitH; dy++) {
        int sy = (int)((long)dy * cH / fitH);
        if (sy < srcY0 || sy >= srcY0 + srcRows) { continue; }
        const uint8_t *srow = &src[(sy - srcY0) * cW];
        uint8_t *drow = &blobPx[(oY + dy) * DISP_W + oX];
        for (int dx = 0; dx < fitW; dx++) {
            int sx = (int)((long)dx * cW / fitW);
            if (sx >= cW) { sx = cW - 1; }
            drow[dx] = srow[sx];
        }
    }

    state->rowsGot += srcRows;
    replyOk1(id, "y", (uint32_t)y.value);
}

// strmShow { seq } -> the frame is already painted into the blob (per-strip),
// so just acknowledge. The renderer is already showing the blob live.
static void onShow(State *state, uint32_t id, FfxCborCursor params) {
    FfxValueResult seq = ffx_cbor_getValue(ffx_cbor_followKey(params, "seq"));

    if (seq.error || (uint32_t)seq.value != state->curSeq ||
        state->rowsGot < state->contentH) {
        ffx_sendErrorReply(id, 85, "incomplete");
        return;
    }

    if (state->status) {
        ffx_sceneNode_setHidden(state->status, true);
        state->status = NULL;
    }

    replyOk1(id, "seq", (uint32_t)seq.value);
}

static void onMessage(FfxEvent event, FfxEventProps props, void *_state) {
    State *state = _state;
    uint32_t id = props.message.id;
    const char *method = props.message.method;
    FfxCborCursor params = *props.message.params;

    if (!state->ready) {
        ffx_sendErrorReply(id, 50, "no memory");
        return;
    }

    if (strcmp(method, "strmCaps") == 0) {
        replyCaps(state, id);
    } else if (strcmp(method, "strmBegin") == 0) {
        onBegin(state, id, params);
    } else if (strcmp(method, "strmRows") == 0) {
        onRows(state, id, params);
    } else if (strcmp(method, "strmShow") == 0) {
        onShow(state, id, params);
    } else {
        ffx_sendErrorReply(id, 1, "unsupported");
    }
}


//////////////////////////
// Input

static void onKeys(FfxEvent event, FfxEventProps props, void *_state) {
    if (props.keys.down & FfxKeyCancel) {
        ffx_popPanel(0);
    }
}


//////////////////////////
// Life-cycle

static int initFunc(FfxScene scene, FfxNode node, void *_state, void *arg) {
    State *state = _state;
    state->scene = scene;

    // One 240x240 display blob. ~58KB; must coexist with NimBLE on the
    // ~100KB heap, so we never allocate a second.
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    printf("[stream] heap: largestBlock=%u free=%u need=%u\n",
      (unsigned)largest, (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
      (unsigned)FRAME_BYTES);

    if (largest >= FRAME_BYTES) {
        state->blob = heap_caps_malloc(FRAME_BYTES, MALLOC_CAP_8BIT);
    }
    state->ready = (state->blob != NULL);

    if (state->ready) {
        initBlob(state->blob);
        state->image = ffx_scene_createImage(scene, (const uint16_t*)state->blob,
          FRAME_BYTES);
        ffx_sceneGroup_appendChild(node, state->image);
    }

    FfxNode label = ffx_scene_createLabel(scene, FfxFontMedium,
      state->ready ? "Stream: waiting..." : "Stream: low memory");
    state->status = label;
    ffx_sceneGroup_appendChild(node, label);
    ffx_sceneNode_setPosition(label, ffx_point(120, 120));
    ffx_sceneLabel_setAlign(label, FfxTextAlignMiddle | FfxTextAlignCenter);
    ffx_sceneLabel_setOutlineColor(label, ffx_color_rgb(0, 0, 0));

    ffx_onEvent(FfxEventMessage, onMessage, state);
    ffx_onEvent(FfxEventKeys, onKeys, state);

    return 0;
}

int pushPanelStream(void) {
    return ffx_pushPanel(initFunc, sizeof(State), FfxPanelStyleSlideLeft, NULL);
}
