#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "firefly-hollows.h"

#include "utils.h"

#include "panel-stream.h"


// This is added from the CMakeLists.txt
#ifndef GIT_COMMIT
#define GIT_COMMIT ("unknown")
#endif


void app_main() {
    vTaskSetApplicationTaskTag(NULL, (void*)NULL);

    FFX_LOG("GIT Commit: %s\n", GIT_COMMIT);

    // Black background, then boot straight into the stream panel (the only one).
    ffx_init(NULL, NULL);
    pushPanelStream();

    while (1) { delay(60000); }
}
