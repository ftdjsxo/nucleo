/*
 * Nucleo - la webapp della sincronizzazione dentro il firmware: i file di os/web, compressi
 * con gzip durante la build (tabella generata da CMakeLists.txt in web_assets.c)
 */
#pragma once
#include <stdint.h>

typedef struct {
    const char *path;       /* "/index.html" */
    const uint8_t *start, *end;
} web_asset_t;

extern const web_asset_t web_assets[];
extern const int web_assets_n;
