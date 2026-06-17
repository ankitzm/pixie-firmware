#include <stdio.h>

#include "firefly-hollows.h"
#include "firefly-scene.h"

#include "./panel-menu.h"
#include "./panel-stream.h"

#include "images/image-arrow.h"


typedef struct State {
    FfxScene scene;
    FfxNode nodeCursor;
} State;


static void onKeys(FfxEvent event, FfxEventProps props, void *_app) {
    State *app = _app;

    if (props.keys.down == FfxKeyOk) {
        uint32_t result = pushPanelStream();
        printf("RESULT-men: %ld\n", result);
    }
}

static int initFunc(FfxScene scene, FfxNode node, void *_app, void *arg) {
    State *app = _app;
    app->scene = scene;

    FfxNode box = ffx_scene_createBox(scene, ffx_size(200, 120));
    ffx_sceneBox_setColor(box, RGBA_DARKER75);
    ffx_sceneGroup_appendChild(node, box);
    ffx_sceneNode_setPosition(box, (FfxPoint){ .x = 20, .y = 30 });

    FfxNode text = ffx_scene_createLabel(scene, FfxFontLarge, "Stream");
    ffx_sceneGroup_appendChild(node, text);
    ffx_sceneNode_setPosition(text, (FfxPoint){ .x = 70, .y = 63 });

    FfxNode cursor = ffx_scene_createImage(scene, image_arrow,
      sizeof(image_arrow));
    ffx_sceneGroup_appendChild(node, cursor);
    ffx_sceneNode_setPosition(cursor, (FfxPoint){ .x = 25, .y = 58 });

    app->nodeCursor = cursor;

    ffx_onEvent(FfxEventKeys, onKeys, app);

    return 0;
}

int pushPanelMenu() {
    return ffx_pushPanel(initFunc, sizeof(State), FfxPanelStyleCoverUp, NULL);
}
