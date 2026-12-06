// SPDX-License-Identifier: MIT
#pragma once

#include <stdint.h>
#include "probe_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PROBE_UI_PAGE_STATUS = 0,
    PROBE_UI_PAGE_FLASH  = 1,
    PROBE_UI_PAGE_SERIAL = 2,
    PROBE_UI_PAGE_WIRING = 3,
    PROBE_UI_PAGE_COUNT  = 4,
} probe_ui_page_t;

void probe_ui_render(probe_px_t *canvas, const probe_status_t *st, probe_ui_page_t page);

#ifdef __cplusplus
}
#endif
