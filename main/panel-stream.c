#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_partition.h"
#include "miniz.h"               // ROM tinfl on the ESP32-C3 (zero flash cost)

#include "firefly-cbor.h"
#include "firefly-hollows.h"
#include "firefly-scene.h"

#include "panel-stream.h"

#include "utils.h"


// "Upload-then-play" media panel (PXD2 format).
//
// The Python server pre-renders an ENTIRE clip into a PXD2 package: one global
// 256-color palette + a per-frame directory + each 240x240 index plane
// DEFLATE-compressed (see web-uploads/pxd.py). The browser uploads the whole
// package into a flash "media" data partition over USB/BLE (one-time). The
// device then loops locally: it INFLATES one frame at a time from flash into a
// single 58KB RAM blob (the scene image) and blits it. The device does no
// resize/quantize/letterbox -- only a cheap inflate + palette blit.
//
// Why this shape (hard device constraints):
//  - ~100KB free heap shared with NimBLE -> one 58KB frame blob + an ~11KB
//    inflate state + a 4KB streaming buffer (~73KB) is the budget; a whole
//    animation can't live in RAM, so it lives compressed in flash.
//  - Flash WRITES stall the cache, so upload and playback are separate phases.
//    Flash READS don't stall, so streaming a compressed frame in is fine.
//  - inflate uses TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF (output IS the whole
//    57600-byte plane) so it needs NO 32KB dictionary buffer, and streams the
//    compressed input in 4KB chunks so the read buffer stays tiny.

#define DISP_W           (240)
#define DISP_H           (240)
#define PAL8_TAG         (0x0138)
#define PLANE            (DISP_W * DISP_H)        // 57600 index bytes
#define BLOB_BYTES       (6 + 512 + PLANE)        // 58118: tag,w,h,pal[256],pixels
#define PLANE_OFF        (6 + 512)                // index plane start in the blob

#define PXD_MAGIC        (0x32445850)             // 'PXD2' little-endian (P,X,D,2)
#define PXD_HEADER       (4 + 12 + 512)           // 528: magic + 6xu16 + palette
#define MAX_FRAMES       (1024)                   // directory fits the 4KB cbuf

#define SECTOR           (4096)
#define MAX_CHUNK        (8192)   // bytes per clipChunk (4-aligned; < 16KB FSP)
#define CBUF             (1024)   // compressed-input streaming buffer (tinfl streams)


typedef enum Phase {
    PhaseIdle = 0,     // waiting for a clip
    PhaseUpload,       // receiving + writing to flash (no playback)
    PhasePlay,         // looping from flash
} Phase;

typedef struct State {
    FfxScene scene;
    FfxNode image;
    FfxNode status;

    uint8_t *blob;                 // the single 58KB display blob. Freed on Cancel.
    tinfl_decompressor *inflator;  // ~11KB inflate state (reused per frame)
    uint8_t *cbuf;                 // 4KB compressed-input streaming buffer
    uint32_t *offsets;             // frameCount+1 cumulative compressed offsets
    bool ready;

    const esp_partition_t *part;   // "media" data partition

    Phase phase;

    // Upload bookkeeping
    uint32_t expectBytes;
    uint32_t wroteBytes;

    // Playback (parsed from the PXD2 header at clipPlay)
    uint16_t frameCount;
    uint16_t fps;
    uint16_t frameIdx;
    uint32_t dataOff;              // flash offset where frame data begins
    uint32_t lastFrameTick;
} State;


// Always-valid static blob shown during upload / on the way out, so freeing the
// big blob can't cause a use-after-free during the slide-out. _renderPal8 always
// reads 256 palette entries then pixels, so size it fully.
static const uint16_t blankBlob[3 + 256 + 32] = {
    PAL8_TAG, 8, 8,
    [3] = 0x1082,   // palette[0] = dark slate; rest 0 -> every pixel index 0
};


static void initBlobHeader(uint8_t *buf) {
    uint16_t *h = (uint16_t*)buf;
    h[0] = PAL8_TAG; h[1] = DISP_W; h[2] = DISP_H;
    uint16_t *pal = &h[3];
    for (int i = 0; i < 256; i++) { pal[i] = 0x1082; }
    memset(buf + PLANE_OFF, 0, PLANE);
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
    ffx_cbor_appendMap(&r, 4);
    ffx_cbor_appendString(&r, "ok");        ffx_cbor_appendNumber(&r, 1);
    ffx_cbor_appendString(&r, "partBytes");  ffx_cbor_appendNumber(&r,
      state->part ? state->part->size : 0);
    ffx_cbor_appendString(&r, "chunk");      ffx_cbor_appendNumber(&r, MAX_CHUNK);
    ffx_cbor_appendString(&r, "ready");      ffx_cbor_appendNumber(&r,
      (state->ready && state->part) ? 1 : 0);
    ffx_sendReply(id, &r);
}


//////////////////////////
// Inflate one PXD2 frame from flash into the blob's index plane (in place).

// Lazily allocate the inflate working buffers (deferred from initFunc so the
// upload phase keeps more heap headroom). Returns false if RAM is too tight.
static bool ensureInflateBuffers(State *state) {
    if (!state->inflator) {
        state->inflator = heap_caps_malloc(sizeof(tinfl_decompressor),
          MALLOC_CAP_8BIT);
    }
    if (!state->cbuf) {
        state->cbuf = heap_caps_malloc(CBUF, MALLOC_CAP_8BIT);
    }
    return state->inflator && state->cbuf;
}

static bool inflateFrame(State *state, uint16_t idx) {
    uint8_t *out = state->blob + PLANE_OFF;
    uint32_t inOff = state->dataOff + state->offsets[idx];
    uint32_t inRemain = state->offsets[idx + 1] - state->offsets[idx];

    tinfl_init(state->inflator);
    size_t outPos = 0;
    while (1) {
        size_t take = (inRemain < CBUF) ? inRemain : CBUF;
        if (take) {
            if (esp_partition_read(state->part, inOff, state->cbuf, take) != ESP_OK) {
                return false;
            }
        }
        size_t inBytes = take;
        size_t outBytes = PLANE - outPos;
        int more = (inRemain - take) > 0;
        mz_uint32 flags = TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF |
          (more ? TINFL_FLAG_HAS_MORE_INPUT : 0);

        tinfl_status st = tinfl_decompress(state->inflator, state->cbuf, &inBytes,
          out, out + outPos, &outBytes, flags);

        inOff += inBytes; inRemain -= inBytes; outPos += outBytes;

        if (st == TINFL_STATUS_DONE) { break; }
        if (st < TINFL_STATUS_DONE) { return false; }     // hard error
        if (!more && inBytes == 0 && outBytes == 0) { return false; }  // truncated
    }
    return outPos == PLANE;
}


//////////////////////////
// Upload protocol

// clipBegin { frames, fps, bytes }  -- erase flash, prepare to receive a PXD2
static void onBegin(State *state, uint32_t id, FfxCborCursor p) {
    FfxValueResult frames = ffx_cbor_getValue(ffx_cbor_followKey(p, "frames"));
    FfxValueResult fps = ffx_cbor_getValue(ffx_cbor_followKey(p, "fps"));
    FfxValueResult bytes = ffx_cbor_getValue(ffx_cbor_followKey(p, "bytes"));

    if (frames.error || fps.error || bytes.error || !state->part ||
        frames.value < 1 || frames.value > MAX_FRAMES ||
        bytes.value < PXD_HEADER || bytes.value > state->part->size) {
        ffx_sendErrorReply(id, 84, "bad begin");
        return;
    }

    state->phase = PhaseUpload;
    state->expectBytes = (uint32_t)bytes.value;
    state->wroteBytes = 0;
    state->frameCount = (uint16_t)frames.value;
    state->fps = (uint16_t)(fps.value ? fps.value : 10);
    state->frameIdx = 0;

    // NOTE: no big up-front erase here -- erasing the whole clip range would
    // block the app task for seconds (cache-stalled), looking like a hang and
    // risking the watchdog. We erase each sector lazily in onChunk instead, so
    // clipBegin replies immediately.
    setStatus(state, "Uploading 0%");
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

    // Lazily erase the sector(s) this chunk lands in. Chunks arrive in
    // increasing, CHUNK-aligned offsets (CHUNK is a multiple of SECTOR), so
    // each sector is erased exactly once -- spreads the erase cost across the
    // upload instead of one big up-front stall.
    size_t eStart = (size_t)off.value & ~(SECTOR - 1);
    size_t eEnd = ((size_t)off.value + data.length + SECTOR - 1) & ~(SECTOR - 1);
    if (esp_partition_erase_range(state->part, eStart, eEnd - eStart) != ESP_OK) {
        ffx_sendErrorReply(id, 0x8f, "erase failed");
        return;
    }

    if (esp_partition_write(state->part, (size_t)off.value, data.bytes,
      data.length) != ESP_OK) {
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

// Parse the PXD2 header + directory from flash and build the offset table.
static bool loadHeader(State *state) {
    uint8_t hdr[PXD_HEADER];
    if (esp_partition_read(state->part, 0, hdr, PXD_HEADER) != ESP_OK) {
        return false;
    }
    uint32_t magic; memcpy(&magic, hdr, 4);
    if (magic != PXD_MAGIC) { return false; }

    // Header layout: magic[4], ver u16(4), flags u16(6), frames u16(8),
    // fps u16(10), w u16(12), h u16(14), palette[256] u16(16).
    uint16_t frames, fps, w, h;
    memcpy(&frames, hdr + 8, 2);  memcpy(&fps, hdr + 10, 2);
    memcpy(&w, hdr + 12, 2);      memcpy(&h, hdr + 14, 2);
    if (frames < 1 || frames > MAX_FRAMES || w != DISP_W || h != DISP_H) {
        return false;
    }
    state->frameCount = frames;
    state->fps = fps ? fps : 10;

    // The global palette lives once in the header; copy it into the blob.
    memcpy(state->blob + 6, hdr + 16, 512);

    // Directory: frames x u32 compressed lengths -> cumulative offset table.
    state->offsets = heap_caps_malloc((frames + 1) * sizeof(uint32_t),
      MALLOC_CAP_8BIT);
    if (!state->offsets) { return false; }

    uint32_t dirOff = PXD_HEADER;
    uint32_t acc = 0;
    state->offsets[0] = 0;
    for (uint16_t i = 0; i < frames; ) {
        uint16_t batch = frames - i;
        if (batch > CBUF / 4) { batch = CBUF / 4; }
        if (esp_partition_read(state->part, dirOff + i * 4u, state->cbuf,
          batch * 4u) != ESP_OK) { return false; }
        for (uint16_t k = 0; k < batch; k++) {
            uint32_t clen; memcpy(&clen, state->cbuf + k * 4, 4);
            acc += clen;
            state->offsets[i + k + 1] = acc;
        }
        i += batch;
    }
    state->dataOff = PXD_HEADER + frames * 4u;

    // Sanity: the data must fit what was uploaded.
    if (state->dataOff + acc > state->expectBytes) { return false; }
    return true;
}

// clipPlay { } -- parse header, decode frame 0, start looping from flash
static void onPlay(State *state, uint32_t id, FfxCborCursor p) {
    if (state->phase != PhaseUpload || state->wroteBytes < state->expectBytes) {
        ffx_sendErrorReply(id, 85, "incomplete");
        return;
    }
    if (state->offsets) { heap_caps_free(state->offsets); state->offsets = NULL; }
    if (!ensureInflateBuffers(state)) {
        ffx_sendErrorReply(id, 51, "play: low memory");
        return;
    }
    if (!loadHeader(state)) {
        ffx_sendErrorReply(id, 86, "bad clip");
        return;
    }
    if (!inflateFrame(state, 0)) {
        ffx_sendErrorReply(id, 87, "inflate failed");
        return;
    }
    state->frameIdx = 0;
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
// Playback (inflates frames from flash into the RAM blob)

static void onRender(FfxEvent event, FfxEventProps props, void *_state) {
    State *state = _state;
    if (state->phase != PhasePlay || !state->blob || state->frameCount == 0) {
        return;
    }

    uint32_t now = ticks();
    uint32_t interval = 1000 / (state->fps ? state->fps : 10);
    if ((now - state->lastFrameTick) < interval) { return; }
    state->lastFrameTick = now;

    // Advance, then inflate the next frame from flash into the index plane.
    // Single buffer -> a brief tear is possible at the frame boundary, accepted.
    uint16_t next = state->frameIdx + 1;
    if (next >= state->frameCount) { next = 0; }
    if (inflateFrame(state, next)) {
        state->frameIdx = next;
    }
}


//////////////////////////
// Input

static void freeBuffers(State *state) {
    if (state->offsets) { heap_caps_free(state->offsets); state->offsets = NULL; }
    if (state->cbuf)    { heap_caps_free(state->cbuf);    state->cbuf = NULL; }
    if (state->inflator){ heap_caps_free(state->inflator);state->inflator = NULL; }
    if (state->blob)    { heap_caps_free(state->blob);    state->blob = NULL; }
}

static void onKeys(FfxEvent event, FfxEventProps props, void *_state) {
    State *state = _state;
    if (props.keys.down & FfxKeyCancel) {
        // Repoint the image at a static blank first so the slide-out animation
        // never reads the freed blob, wait one+ render pass, then free.
        state->phase = PhaseIdle;
        if (state->blob && state->image) {
            ffx_sceneImage_setData(state->image, blankBlob, sizeof(blankBlob));
        }
        if (state->blob) { delay(50); }
        freeBuffers(state);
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
    size_t freeNow = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    printf("[stream] heap: largestBlock=%u free=%u need=%u part=%s\n",
      (unsigned)largest, (unsigned)freeNow, (unsigned)BLOB_BYTES,
      state->part ? "yes" : "MISSING");

    // Up front we allocate ONLY the 58KB display blob (the scene image points at
    // it, and it's all the upload phase needs). The ~12KB inflate buffers are
    // allocated lazily at clipPlay, so the upload keeps maximum heap headroom
    // and the 68KB largest block isn't carved up before the blob can claim it.
    if (largest >= BLOB_BYTES) {
        state->blob = heap_caps_malloc(BLOB_BYTES, MALLOC_CAP_8BIT);
    }
    state->ready = (state->blob != NULL);
    if (!state->ready) { freeBuffers(state); }

    if (state->ready) {
        initBlobHeader(state->blob);
        state->image = ffx_scene_createImage(scene, (const uint16_t*)state->blob,
          BLOB_BYTES);
        ffx_sceneGroup_appendChild(node, state->image);
    }

    static char msgbuf[40];
    const char *msg = "Stream: ready";
    if (!state->ready) {
        // Show the numbers so a low-memory failure can be diagnosed on-screen.
        snprintf(msgbuf, sizeof(msgbuf), "lowmem blk=%uK free=%uK",
          (unsigned)(largest / 1024), (unsigned)(freeNow / 1024));
        msg = msgbuf;
    } else if (!state->part) {
        msg = "Stream: no media part";
    }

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
