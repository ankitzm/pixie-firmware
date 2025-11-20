#include <stdio.h>

#include "firefly-hollows.h"
#include "firefly-scene.h"

#include "utils.h"

#include "panel-gallery.h"

#include "images/video-fox.h"
#include "images/video-nyan.h"
#include "images/video-rroll.h"
#include "images/video-shiba.h"

typedef struct State {
    int index;
    FfxScene scene;
    FfxNode image;
} State;

static void setFrame(State *state) {
    switch (state->index) {
        case 0: {
            const size_t frameCount = 13; // shiba
            uint32_t frame = (ticks() / 100) % frameCount; // ~10fps
            const uint16_t *frames[] = {
                image_shiba_0, image_shiba_1, image_shiba_2, image_shiba_3,
                image_shiba_4, image_shiba_5, image_shiba_6, image_shiba_7,
                image_shiba_8, image_shiba_9, image_shiba_10, image_shiba_11,
                image_shiba_12
            };
            ffx_sceneImage_setData(state->image, frames[frame], sizeof(image_shiba_0));
            break;
        }
        case 1: {
            const size_t frameCount = 8; // nyan
            uint32_t frame = (ticks() / 100) % frameCount; // 10fps
            const uint16_t *frames[] = {
                image_nyan_0, image_nyan_1, image_nyan_2, image_nyan_3,
                image_nyan_4, image_nyan_5, image_nyan_6, image_nyan_7
            };
            ffx_sceneImage_setData(state->image, frames[frame], sizeof(image_nyan_0));
            break;
        }
        case 2: {
            const size_t frameCount = 47; // fox
            uint32_t frame = (ticks() / 50) % frameCount; // 20fps
            const uint16_t *frames[] = {
                image_fox_0, image_fox_1, image_fox_2, image_fox_3, image_fox_4,
                image_fox_5, image_fox_6, image_fox_7, image_fox_8, image_fox_9,
                image_fox_10, image_fox_11, image_fox_12, image_fox_13,
                image_fox_14, image_fox_15, image_fox_16, image_fox_17,
                image_fox_18, image_fox_19, image_fox_20, image_fox_21,
                image_fox_22, image_fox_23, image_fox_24, image_fox_25,
                image_fox_26, image_fox_27, image_fox_28, image_fox_29,
                image_fox_30, image_fox_31, image_fox_32, image_fox_33,
                image_fox_34, image_fox_35, image_fox_36, image_fox_37,
                image_fox_38, image_fox_39, image_fox_40, image_fox_41,
                image_fox_42, image_fox_43, image_fox_44, image_fox_45,
                image_fox_46
            };
            ffx_sceneImage_setData(state->image, frames[frame], sizeof(image_fox_0));
            break;
        }
        case 3: {
            const size_t frameCount = 27; // rroll
            uint32_t frame = (ticks() / 80) % frameCount; // ~12.5fps
            const uint16_t *frames[] = {
                image_rroll_0, image_rroll_1, image_rroll_2, image_rroll_3,
                image_rroll_4, image_rroll_5, image_rroll_6, image_rroll_7,
                image_rroll_8, image_rroll_9, image_rroll_10, image_rroll_11,
                image_rroll_12, image_rroll_13, image_rroll_14, image_rroll_15,
                image_rroll_16, image_rroll_17, image_rroll_18, image_rroll_19,
                image_rroll_20, image_rroll_21, image_rroll_22, image_rroll_23,
                image_rroll_24, image_rroll_25, image_rroll_26
            };
            ffx_sceneImage_setData(state->image, frames[frame], sizeof(image_rroll_0));
            break;
        }
    }
}

static void onKeys(FfxEvent event, FfxEventProps props, void *_state) {
    State *state = _state;

    if (props.keys.down & FfxKeyCancel) {
        ffx_popPanel(0);
        return;
    }

    if ((~props.keys.down) & props.keys.changed & FfxKeyNorth) {
        state->index = (state->index + 3) % 4; // previous
    }

    if ((~props.keys.down) & props.keys.changed & FfxKeySouth) {
        state->index = (state->index + 1) % 4; // next
    }
}

static void onRender(FfxEvent event, FfxEventProps props, void *_state) {
    State *state = _state;
    setFrame(state);
}

static int initFunc(FfxScene scene, FfxNode node, void *_state, void *arg) {
    State *state = _state;
    state->scene = scene;
    state->index = 0;

    FfxNode img = ffx_scene_createImage(scene, image_shiba_0, sizeof(image_shiba_0));
    state->image = img;
    ffx_sceneGroup_appendChild(node, img);

    ffx_onEvent(FfxEventRenderScene, onRender, state);
    ffx_onEvent(FfxEventKeys, onKeys, state);

    return 0;
}

int pushPanelGallery() {
    return ffx_pushPanel(initFunc, sizeof(State), FfxPanelStyleSlideLeft, NULL);
}





