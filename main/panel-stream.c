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


// PIXIE STREAM -- the only panel. Boots straight here.
//
// Pipeline: the host server pre-renders a whole clip into a PXD2 package (one
// global 256-color palette + a per-frame directory + each 240x240 index plane
// DEFLATE-compressed -- see web-uploads/pxd.py). The browser uploads the whole
// package into a flash "media" partition over USB/BLE, then the device loops
// locally: it INFLATES one frame at a time from flash (ROM tinfl) into a single
// 58KB RAM blob and blits it. The device does no resize/quantize/letterbox.
//
// Everything the device is doing is shown on screen as text, so a black screen
// never hides a failure.
//
// RAM budget (~93KB free, shared with NimBLE):
//   - upload phase needs only the 58KB blob -> allocated up front.
//   - the ~12KB inflate buffers are allocated lazily at clipPlay.
//   - per-chunk lazy flash erase (no multi-second up-front erase stall).

#define DISP_W           (240)
#define DISP_H           (240)
#define PAL8_TAG         (0x0138)
#define PLANE            (DISP_W * DISP_H)        // 57600 index bytes
#define BLOB_BYTES       (6 + 512 + PLANE)        // 58118: tag,w,h,pal[256],pixels
#define PLANE_OFF        (6 + 512)                // index plane start in the blob

#define PXD_MAGIC        (0x32445850)             // 'PXD2' little-endian
#define PXD_HEADER       (4 + 12 + 512)           // 528: magic + 6xu16 + palette
#define MAX_FRAMES       (1024)

#define SECTOR           (4096)
#define ERASE_BLOCK      (65536)  // erase ahead in 64KB blocks (fast block-erase)
#define MAX_CHUNK        (15360)  // bytes per clipChunk -- near the 16KB FSP cap
                                  // (erase is decoupled: lazy 64KB block-erase)
#define CBUF             (1024)   // compressed-input streaming buffer


typedef enum Phase {
    PhaseIdle = 0,     // ready, waiting for a clip
    PhaseUpload,       // receiving + writing to flash
    PhasePlay,         // looping from flash
} Phase;

typedef struct State {
    FfxScene scene;
    FfxNode image;       // the video frame (shown during playback)
    FfxNode title;       // "PIXIE STREAM"
    FfxNode big;         // main status line
    FfxNode small;       // detail / counters line

    uint8_t *blob;                 // single 58KB display blob (alloc up front)
    tinfl_decompressor *inflator;  // ~11KB inflate state (alloc at clipPlay)
    uint8_t *cbuf;                 // compressed-input buffer (alloc at clipPlay)
    uint32_t *offsets;             // frameCount+1 cumulative compressed offsets
    bool ready;

    const esp_partition_t *part;   // "media" data partition

    Phase phase;

    uint32_t expectBytes;
    uint32_t wroteBytes;
    uint32_t erasedUpTo;           // flash erased ahead of writes, in 64KB blocks
    uint32_t validBytes;           // extent of the clip currently stored in flash
    uint32_t lastShownPct;
    uint32_t lastChunkTick;        // for per-chunk timing diagnostics
    bool checkedStored;            // boot auto-play attempted yet?

    uint16_t frameCount;
    uint16_t fps;
    uint16_t frameIdx;
    uint32_t dataOff;
    uint32_t lastFrameTick;
} State;


// Always-valid static blob shown during upload / on the way out.
static const uint16_t blankBlob[3 + 256 + 32] = {
    PAL8_TAG, 8, 8,
    [3] = 0x0000,   // palette[0] = black
};


static void initBlobHeader(uint8_t *buf) {
    uint16_t *h = (uint16_t*)buf;
    h[0] = PAL8_TAG; h[1] = DISP_W; h[2] = DISP_H;
    uint16_t *pal = &h[3];
    for (int i = 0; i < 256; i++) { pal[i] = 0x0000; }   // all black until a clip loads
    memset(buf + PLANE_OFF, 0, PLANE);
}


//////////////////////////
// On-screen status (text is the UI)

static void setBig(State *s, const char *t)   { if (s->big)   { ffx_sceneLabel_setText(s->big, t); } }
static void setSmall(State *s, const char *t) { if (s->small) { ffx_sceneLabel_setText(s->small, t); } }

static void showText(State *s, bool show) {
    if (s->title) { ffx_sceneNode_setHidden(s->title, !show); }
    if (s->big)   { ffx_sceneNode_setHidden(s->big, !show); }
    if (s->small) { ffx_sceneNode_setHidden(s->small, !show); }
    if (s->image) { ffx_sceneNode_setHidden(s->image, show); }
}

static void showError(State *s, const char *what) {
    setBig(s, "ERROR");
    setSmall(s, what);
    showText(s, true);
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

static bool ensureInflateBuffers(State *state) {
    if (!state->inflator) {
        state->inflator = heap_caps_malloc(sizeof(tinfl_decompressor), MALLOC_CAP_8BIT);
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
        if (st < TINFL_STATUS_DONE) { return false; }
        // No progress (e.g. corrupt/over-long data that fills the plane and then
        // can't proceed) -> bail, REGARDLESS of `more`. Without this a bad stored
        // clip would infinite-loop here and hang the boot auto-play.
        if (inBytes == 0 && outBytes == 0) { return false; }
    }
    return outPos == PLANE;
}


//////////////////////////
// Upload protocol

// clipBegin { frames, fps, bytes }  -- prepare to receive a PXD2 package
static void onBegin(State *state, uint32_t id, FfxCborCursor p) {
    FfxValueResult frames = ffx_cbor_getValue(ffx_cbor_followKey(p, "frames"));
    FfxValueResult fps = ffx_cbor_getValue(ffx_cbor_followKey(p, "fps"));
    FfxValueResult bytes = ffx_cbor_getValue(ffx_cbor_followKey(p, "bytes"));

    if (frames.error || fps.error || bytes.error || !state->part ||
        frames.value < 1 || frames.value > MAX_FRAMES ||
        bytes.value < PXD_HEADER || bytes.value > state->part->size) {
        showError(state, "bad clip header");
        ffx_sendErrorReply(id, 84, "bad begin");
        return;
    }

    state->phase = PhaseUpload;
    state->expectBytes = (uint32_t)bytes.value;
    state->wroteBytes = 0;
    state->erasedUpTo = 0;
    state->frameCount = (uint16_t)frames.value;
    state->fps = (uint16_t)(fps.value ? fps.value : 10);
    state->frameIdx = 0;
    state->lastShownPct = 999;

    char d[40];
    snprintf(d, sizeof(d), "%u frames  %luKB",
      state->frameCount, (unsigned long)(state->expectBytes / 1024));
    setBig(state, "Receiving 0%");
    setSmall(state, d);
    showText(state, true);

    // No big up-front erase: erase each sector lazily as chunks arrive.
    replyOk1(id, "frames", state->frameCount);
}

// clipChunk { off, data }  -- erase the target sector(s), write the bytes
static void onChunk(State *state, uint32_t id, FfxCborCursor p) {
    FfxValueResult off = ffx_cbor_getValue(ffx_cbor_followKey(p, "off"));
    FfxDataResult data = ffx_cbor_getData(ffx_cbor_followKey(p, "data"));

    if (state->phase != PhaseUpload || off.error || data.error ||
        (off.value & 0x3) || (data.length & 0x3) ||
        data.length == 0 || data.length > MAX_CHUNK ||
        off.value + data.length > state->part->size) {
        showError(state, "bad chunk");
        ffx_sendErrorReply(id, 84, "bad chunk");
        return;
    }

    // KEY: reply BEFORE touching flash. A flash erase/write disables the cache
    // and stalls the USB peripheral, so the host's IN polls get NAK'd and macOS
    // backs off ~2.7s before reading the reply -- that was the whole "5KB/s". So
    // we copy the chunk out of the (zero-copy) message buffer into the spare blob
    // (unused during upload), reply instantly, THEN do the flash while the next
    // chunk is already streaming in.
    uint32_t coff = (uint32_t)off.value;
    uint32_t clen = data.length;
    memcpy(state->blob, data.bytes, clen);
    replyOk1(id, "off", coff);

    // Erase ahead in 64KB blocks (block-erase is far faster per byte), then write.
    uint32_t need = coff + clen;
    while (state->erasedUpTo < need) {
        size_t eLen = ERASE_BLOCK;
        if (state->erasedUpTo + eLen > state->part->size) {
            eLen = state->part->size - state->erasedUpTo;
        }
        if (esp_partition_erase_range(state->part, state->erasedUpTo, eLen) != ESP_OK) {
            showError(state, "flash erase failed");
            return;
        }
        state->erasedUpTo += eLen;
    }
    // Write in small pieces: each esp_partition_write disables the cache (freezing
    // the USB peripheral). A long freeze makes macOS NAK-stall the next USB
    // transfer ~2.7s (the real "5KB/s"). Short pieces -> the USB task is serviced
    // between them, so the host never stalls.
    for (uint32_t w = 0; w < clen; w += 1024) {
        uint32_t n = (clen - w < 1024) ? (clen - w) : 1024;
        if (esp_partition_write(state->part, coff + w, state->blob + w, n) != ESP_OK) {
            showError(state, "flash write failed");
            return;
        }
    }

    state->wroteBytes = coff + clen;
    uint32_t pct = state->expectBytes ?
      (state->wroteBytes * 100 / state->expectBytes) : 0;
    if (pct != state->lastShownPct) {
        state->lastShownPct = pct;
        char m[24];
        snprintf(m, sizeof(m), "Receiving %lu%%", (unsigned long)pct);
        setBig(state, m);
    }
}

// Parse the PXD2 header + directory from flash and build the offset table.
static bool loadHeader(State *state) {
    uint8_t hdr[PXD_HEADER];
    if (esp_partition_read(state->part, 0, hdr, PXD_HEADER) != ESP_OK) {
        return false;
    }
    uint32_t magic; memcpy(&magic, hdr, 4);
    if (magic != PXD_MAGIC) { return false; }

    // magic[4], ver(4), flags(6), frames(8), fps(10), w(12), h(14), palette(16).
    uint16_t frames, fps, w, h;
    memcpy(&frames, hdr + 8, 2);  memcpy(&fps, hdr + 10, 2);
    memcpy(&w, hdr + 12, 2);      memcpy(&h, hdr + 14, 2);
    if (frames < 1 || frames > MAX_FRAMES || w != DISP_W || h != DISP_H) {
        return false;
    }
    state->frameCount = frames;
    state->fps = fps ? fps : 10;

    memcpy(state->blob + 6, hdr + 16, 512);   // global palette into the blob

    state->offsets = heap_caps_malloc((frames + 1) * sizeof(uint32_t), MALLOC_CAP_8BIT);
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
    if (state->dataOff + acc > state->expectBytes) { return false; }
    state->validBytes = state->dataOff + acc;   // extent of this clip in flash
    return true;
}

// Wipe any old-clip data left in flash beyond the new clip + erased region, in
// 64KB blocks. Bounded by oldExtent; keeps storage clean after a smaller upload.
static void wipeLeftover(State *state, uint32_t oldExtent) {
    uint32_t p = state->erasedUpTo;
    if (oldExtent <= p) { return; }
    setBig(state, "Cleaning up...");
    while (p < oldExtent && p < state->part->size) {
        size_t eLen = ERASE_BLOCK;
        if (p + eLen > state->part->size) { eLen = state->part->size - p; }
        if (esp_partition_erase_range(state->part, p, eLen) != ESP_OK) { break; }
        p += eLen;
    }
    state->erasedUpTo = p;
}

// clipPlay { } -- decode + start looping from flash
static void onPlay(State *state, uint32_t id, FfxCborCursor p) {
    if (state->phase != PhaseUpload || state->wroteBytes < state->expectBytes) {
        ffx_sendErrorReply(id, 85, "incomplete");
        return;
    }
    setBig(state, "Decoding...");
    setSmall(state, "");

    uint32_t oldValid = state->validBytes;   // extent of the previous clip

    if (state->offsets) { heap_caps_free(state->offsets); state->offsets = NULL; }
    if (!ensureInflateBuffers(state)) {
        showError(state, "low memory (play)");
        ffx_sendErrorReply(id, 51, "play: low memory");
        return;
    }
    if (!loadHeader(state)) {
        showError(state, "bad clip data");
        ffx_sendErrorReply(id, 86, "bad clip");
        return;
    }

    // Clean up: wipe any old-clip data left beyond the new (smaller) clip.
    wipeLeftover(state, oldValid);

    if (!inflateFrame(state, 0)) {
        showError(state, "decode failed");
        ffx_sendErrorReply(id, 87, "inflate failed");
        return;
    }
    state->frameIdx = 0;
    state->lastFrameTick = ticks();
    state->phase = PhasePlay;
    showText(state, false);     // hide text, show the video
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

    // One-shot boot auto-play of a clip already stored in flash (deferred here
    // so corrupt flash data can't hang initFunc before clipCaps is reachable).
    if (!state->checkedStored && state->phase == PhaseIdle &&
        state->ready && state->part) {
        state->checkedStored = true;
        state->expectBytes = state->part->size;
        if (loadHeader(state) && inflateFrame(state, 0)) {
            state->frameIdx = 0;
            state->lastFrameTick = ticks();
            state->phase = PhasePlay;
            showText(state, false);
        } else {
            if (state->offsets) { heap_caps_free(state->offsets); state->offsets = NULL; }
            state->expectBytes = 0;
        }
        return;
    }

    if (state->phase != PhasePlay || !state->blob || state->frameCount == 0) {
        return;
    }
    uint32_t now = ticks();
    uint32_t interval = 1000 / (state->fps ? state->fps : 10);
    if ((now - state->lastFrameTick) < interval) { return; }
    state->lastFrameTick = now;

    uint16_t next = state->frameIdx + 1;
    if (next >= state->frameCount) { next = 0; }
    if (inflateFrame(state, next)) { state->frameIdx = next; }
}


//////////////////////////
// Input + life-cycle

static void freeBuffers(State *state) {
    if (state->offsets) { heap_caps_free(state->offsets); state->offsets = NULL; }
    if (state->cbuf)    { heap_caps_free(state->cbuf);    state->cbuf = NULL; }
    if (state->inflator){ heap_caps_free(state->inflator);state->inflator = NULL; }
    if (state->blob)    { heap_caps_free(state->blob);    state->blob = NULL; }
}

static void onKeys(FfxEvent event, FfxEventProps props, void *_state) {
    State *state = _state;
    // Stream is the only panel -- Cancel just stops playback and returns to idle
    // (re-arming for another upload), it does NOT pop the panel.
    if (props.keys.down & FfxKeyCancel) {
        if (state->phase == PhasePlay) {
            state->phase = PhaseIdle;
            if (state->image) {
                ffx_sceneImage_setData(state->image, blankBlob, sizeof(blankBlob));
            }
            setBig(state, "Ready");
            setSmall(state, "Upload from browser");
            showText(state, true);
        }
    }
}

static FfxNode label(FfxScene scene, FfxNode node, FfxFont font,
  int y, const char *text) {
    FfxNode n = ffx_scene_createLabel(scene, font, text);
    ffx_sceneGroup_appendChild(node, n);
    ffx_sceneNode_setPosition(n, ffx_point(120, y));
    ffx_sceneLabel_setAlign(n, FfxTextAlignMiddle | FfxTextAlignCenter);
    ffx_sceneLabel_setOutlineColor(n, ffx_color_rgb(0, 0, 0));
    return n;
}

static int initFunc(FfxScene scene, FfxNode node, void *_state, void *arg) {
    State *state = _state;
    state->scene = scene;
    state->phase = PhaseIdle;
    state->validBytes = 0;
    state->erasedUpTo = 0;
    state->checkedStored = false;

    state->part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "media");

    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    size_t freeNow = heap_caps_get_free_size(MALLOC_CAP_8BIT);

    // Allocate the 58KB blob FIRST (it needs the largest contiguous block), then
    // the ~12KB inflate buffers -- up front while the heap is fresh, so play-time
    // fragmentation can't leave the 11KB inflate state homeless ("low mem play").
    if (largest >= BLOB_BYTES) {
        state->blob = heap_caps_malloc(BLOB_BYTES, MALLOC_CAP_8BIT);
        ensureInflateBuffers(state);
    }
    state->ready = (state->blob && state->inflator && state->cbuf);

    if (state->ready) {
        initBlobHeader(state->blob);
        state->image = ffx_scene_createImage(scene, (const uint16_t*)state->blob,
          BLOB_BYTES);
        ffx_sceneGroup_appendChild(node, state->image);
        ffx_sceneNode_setHidden(state->image, true);   // hidden until a clip plays
    }

    state->title = label(scene, node, FfxFontMedium, 70, "PIXIE STREAM");
    state->big = label(scene, node, FfxFontLarge, 120, "Ready");
    state->small = label(scene, node, FfxFontSmall, 160, "Upload from browser");

    if (!state->ready) {
        static char m[40];
        snprintf(m, sizeof(m), "blk=%uK free=%uK",
          (unsigned)(largest / 1024), (unsigned)(freeNow / 1024));
        setBig(state, "NO MEMORY");
        setSmall(state, m);
    } else if (!state->part) {
        setBig(state, "NO MEDIA PART");
        setSmall(state, "reflash partitions");
    }
    // NOTE: the boot auto-play of a stored clip is DEFERRED to the first
    // onRender (below) -- never run blocking flash/inflate work here in initFunc,
    // or a corrupt stored clip could hang before the message handler registers
    // and the device would be unreachable ("NOT READY").

    ffx_onEvent(FfxEventMessage, onMessage, state);
    ffx_onEvent(FfxEventRenderScene, onRender, state);
    ffx_onEvent(FfxEventKeys, onKeys, state);

    return 0;
}

int pushPanelStream(void) {
    return ffx_pushPanel(initFunc, sizeof(State), FfxPanelStyleSlideLeft, NULL);
}
