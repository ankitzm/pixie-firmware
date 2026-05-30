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
//   offset 518 : uint8  pixels[width*height]  (240*240 = 57600 bytes)
//
// Total = 6 + 512 + 57600 = 58118 bytes. Row y begins at byte 518 + y*240.

#define FRAME_W            (240)
#define FRAME_H            (240)
#define PAL8_TAG           (0x0138)

#define HEADER_BYTES       (6)
#define PALETTE_BYTES      (512)
#define PIXELS_OFFSET      (HEADER_BYTES + PALETTE_BYTES)   // 518
#define PIXELS_BYTES       (FRAME_W * FRAME_H)              // 57600
#define FRAME_BYTES        (PIXELS_OFFSET + PIXELS_BYTES)   // 58118

// Largest single strip we will accept (in rows). The browser sends 48-row
// strips (11520 bytes), comfortably under the 16KB FSP message cap.
#define MAX_STRIP_ROWS     (60)


typedef struct State {
    FfxScene scene;
    FfxNode image;

    // Two full-frame buffers. `back` is the one currently being filled by
    // incoming messages; the other is what the renderer is reading. When a
    // frame completes, `pending` is set to `back` and the render handler
    // swaps roles on its next pass.
    uint8_t *bufA;
    uint8_t *bufB;
    uint8_t *back;
    volatile uint8_t *pending;

    // The sequence number of the frame currently being assembled into `back`
    uint32_t curSeq;

    // Count of rows received for the in-progress frame
    uint16_t rowsGot;

    // One-frame reuse guard. onShow hands a buffer to the renderer and flips
    // `back` to the old front. But the IO task may still render that old front
    // for up to one more frame (it snapshotted the pointer for the in-flight
    // frame; the switch lands at its next sequence). So the new `back` is not
    // safe to overwrite until the IO task has advanced at least once. We set
    // this true on swap and clear it on the next onRender (same task as
    // onShow/onBegin, so no locking needed); onBegin refuses with BUSY until
    // it clears. With one-message-in-flight + a BLE RTT between frames this
    // never actually trips, but it makes the guarantee explicit rather than
    // timing-dependent.
    bool awaitingRenderTick;

    // True once at least the front buffer was allocated
    bool ready;

    // True if only one buffer fit (write directly into the displayed buffer)
    bool singleBuf;

    // On-screen status label
    FfxNode status;
} State;


// Write a valid pal8 header (tag/w/h) and a neutral gray palette into a
// freshly allocated buffer so the image node always references renderable
// data, even before the first frame arrives.
static void initBlobHeader(uint8_t *buf) {
    uint16_t *h = (uint16_t*)buf;
    h[0] = PAL8_TAG;
    h[1] = FRAME_W;
    h[2] = FRAME_H;

    // Gray-ramp palette so an un-pushed frame is visibly "no signal" rather
    // than garbage; index i -> a gray of intensity i.
    uint16_t *pal = &h[3];
    for (int i = 0; i < 256; i++) {
        uint16_t r = (i >> 3) & 0x1f;
        uint16_t g = (i >> 2) & 0x3f;
        uint16_t b = (i >> 3) & 0x1f;
        pal[i] = (r << 11) | (g << 5) | b;
    }

    // Clear pixels to palette index 0 (black-ish)
    memset(buf + PIXELS_OFFSET, 0, PIXELS_BYTES);
}


//////////////////////////
// Reply helpers

// NOTE: replies use numbers (1/0) for booleans, not ffx_cbor_appendBoolean.
// The firmware's CBOR reader asserts on boolean values: getInfo() leaves
// info.data == NULL for FfxCborTypeBoolean, and ffx_cbor_getValue() (called
// by ffx_cbor_dump on every outgoing reply in sendMessage) then trips
// `assert(info.data != NULL)` and panics. Numbers walk fine. The webapp
// treats the field as truthy, so 1/0 is equivalent on the wire.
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
    ffx_cbor_appendNumber(&reply, FRAME_W);
    ffx_cbor_appendString(&reply, "h");
    ffx_cbor_appendNumber(&reply, FRAME_H);
    ffx_cbor_appendString(&reply, "fmt");
    ffx_cbor_appendNumber(&reply, 0x38);
    ffx_cbor_appendString(&reply, "maxRows");
    ffx_cbor_appendNumber(&reply, MAX_STRIP_ROWS);
    ffx_cbor_appendString(&reply, "ready");
    ffx_cbor_appendNumber(&reply, state->ready ? 1 : 0);
    ffx_sendReply(id, &reply);
}


//////////////////////////
// Message dispatch

// strmBegin { seq, pal:<512 bytes> }
static void onBegin(State *state, uint32_t id, FfxCborCursor params) {
    FfxCborCursor cSeq = ffx_cbor_followKey(params, "seq");
    FfxCborCursor cPal = ffx_cbor_followKey(params, "pal");

    FfxValueResult seq = ffx_cbor_getValue(cSeq);
    FfxDataResult pal = ffx_cbor_getData(cPal);

    if (seq.error || pal.error || pal.length != PALETTE_BYTES) {
        ffx_sendErrorReply(id, 84, "bad begin");
        return;
    }

    // The previously published frame hasn't been picked up by the renderer
    // yet; the back buffer may still be in flight. Ask the client to retry.
    if (state->awaitingRenderTick) {
        ffx_sendErrorReply(id, 0x91, "busy");
        return;
    }

    // Start a fresh frame in the back buffer
    uint16_t *h = (uint16_t*)state->back;
    h[0] = PAL8_TAG;
    h[1] = FRAME_W;
    h[2] = FRAME_H;
    memcpy(state->back + HEADER_BYTES, pal.bytes, PALETTE_BYTES);

    state->curSeq = (uint32_t)seq.value;
    state->rowsGot = 0;

    replyOk1(id, "seq", state->curSeq);
}

// strmRows { seq, y, h, data:<h*240 bytes> }
static void onRows(State *state, uint32_t id, FfxCborCursor params) {
    FfxValueResult seq = ffx_cbor_getValue(ffx_cbor_followKey(params, "seq"));
    FfxValueResult y = ffx_cbor_getValue(ffx_cbor_followKey(params, "y"));
    FfxValueResult h = ffx_cbor_getValue(ffx_cbor_followKey(params, "h"));
    FfxDataResult data = ffx_cbor_getData(ffx_cbor_followKey(params, "data"));

    if (seq.error || y.error || h.error || data.error) {
        ffx_sendErrorReply(id, 84, "bad rows");
        return;
    }

    // Stale strip from a previous frame, or mismatched dimensions
    if ((uint32_t)seq.value != state->curSeq ||
        h.value == 0 || h.value > MAX_STRIP_ROWS ||
        y.value + h.value > FRAME_H ||
        data.length != h.value * FRAME_W) {
        ffx_sendErrorReply(id, 85, "reject rows");
        return;
    }

    // Copy the strip into its final position in the back buffer
    memcpy(state->back + PIXELS_OFFSET + (y.value * FRAME_W),
      data.bytes, data.length);
    state->rowsGot += (uint16_t)h.value;

    replyOk1(id, "y", (uint32_t)y.value);
}

// strmShow { seq } -> publish the completed back buffer for display
static void onShow(State *state, uint32_t id, FfxCborCursor params) {
    FfxValueResult seq = ffx_cbor_getValue(ffx_cbor_followKey(params, "seq"));

    if (seq.error || (uint32_t)seq.value != state->curSeq ||
        state->rowsGot < FRAME_H) {
        ffx_sendErrorReply(id, 85, "incomplete");
        return;
    }

    // Single-buffer mode: we wrote strips straight into the displayed buffer;
    // it's already on screen. Nothing to swap. (The status label is hidden on
    // the first show.) No reuse guard needed: next frame overwrites in place.
    if (state->singleBuf) {
        if (state->status) {
            ffx_sceneNode_setHidden(state->status, true);
            state->status = NULL;
        }
        replyOk1(id, "seq", (uint32_t)seq.value);
        return;
    }

    // Double-buffer: publish the freshly filled buffer for the render task to
    // show, and immediately flip `back` to the other buffer so the next
    // strmBegin (which can't arrive until we reply, since the protocol is
    // one-message-in-flight) fills the buffer we're NOT about to display. The
    // flip happens here on the message task; the render task only reads/clears
    // `pending`. This keeps the message task off the buffer the display reads.
    uint8_t *shown = state->back;
    state->back = (shown == state->bufA) ? state->bufB : state->bufA;
    state->pending = shown;
    state->awaitingRenderTick = true;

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
// Render + input

static void onRender(FfxEvent event, FfxEventProps props, void *_state) {
    State *state = _state;

    // A completed frame is waiting; point the image node at it. The renderer
    // snapshots the image pointer once per pass (sequenceFunc in node-image.c),
    // so updating it here between passes is tear-free. The message task already
    // flipped `back` away from this buffer in onShow, so it is safe to display.
    uint8_t *pending = (uint8_t*)state->pending;
    if (pending) {
        // This tick re-points the image at the new front. The IO task may
        // still render the OLD front (now `back`) for up to one more of its
        // frames, so we must NOT clear the guard yet.
        ffx_sceneImage_setData(state->image, (const uint16_t*)pending,
          FRAME_BYTES);
        state->pending = NULL;

        // First frame has arrived; hide the "waiting" status label so it
        // doesn't overlay the stream.
        if (state->status) {
            ffx_sceneNode_setHidden(state->status, true);
            state->status = NULL;
        }
    } else if (state->awaitingRenderTick) {
        // A later tick with nothing pending: at least one full render pass has
        // happened since the swap, so the IO task has advanced past the old
        // front. The new back buffer is now safe to overwrite.
        state->awaitingRenderTick = false;
    }
}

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
    state->pending = NULL;

    // Try to allocate two full-frame buffers (tear-free double-buffer). The
    // heap is shared with NimBLE on this ~400KB-SRAM part, so two contiguous
    // 58KB blocks often won't fit. Fall back to a single buffer: the message
    // task writes strips directly into the displayed buffer. At 1-2fps over
    // BLE any mid-frame tear is invisible.
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    size_t freeAll = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    printf("[stream] heap: largestBlock=%u free=%u need=%u\n",
      (unsigned)largest, (unsigned)freeAll, (unsigned)FRAME_BYTES);

    if (largest >= FRAME_BYTES) {
        state->bufA = heap_caps_malloc(FRAME_BYTES, MALLOC_CAP_8BIT);
    }
    if (state->bufA && largest >= 2 * FRAME_BYTES) {
        state->bufB = heap_caps_malloc(FRAME_BYTES, MALLOC_CAP_8BIT);
    }

    state->ready = (state->bufA != NULL);
    state->singleBuf = (state->bufB == NULL);

    if (state->ready) {
        initBlobHeader(state->bufA);
        // Single-buffer: back == front == bufA. Double-buffer: back = bufB.
        if (state->bufB) {
            initBlobHeader(state->bufB);
            state->back = state->bufB;
        } else {
            state->back = state->bufA;
        }

        state->image = ffx_scene_createImage(scene, (const uint16_t*)state->bufA,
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
    ffx_onEvent(FfxEventRenderScene, onRender, state);
    ffx_onEvent(FfxEventKeys, onKeys, state);

    return 0;
}

int pushPanelStream(void) {
    return ffx_pushPanel(initFunc, sizeof(State), FfxPanelStyleSlideLeft, NULL);
}
