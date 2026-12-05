// SPDX-License-Identifier: MIT
#pragma once

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t probe_web_start(uint16_t port);
void probe_web_stop(void);

#ifdef __cplusplus
}
#endif
