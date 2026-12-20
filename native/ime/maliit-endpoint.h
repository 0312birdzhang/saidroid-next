#pragma once

#include <stdlib.h>
#include <string.h>

static inline int sd_maliit_projected(void) {
    const char *projection = getenv("SAILDROID_PROJECTION");
    return projection && strcmp(projection, "1") == 0;
}

#define SD_MALIIT_CAR_DIR "/sailplay-maliit"
#define SD_MALIIT_PHONE_DIR "/maliit-server"
