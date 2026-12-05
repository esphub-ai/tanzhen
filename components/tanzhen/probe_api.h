// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Unified JSON API router shared by:
 *   - EspHub MQTT messages (devices_send / eh_message_receive)
 *   - HTTP REST API (POST /api/cmd and route-specific endpoints)
 *   - EspHub Remote CLI (eh_cmd_register("probe", ...))
 *
 * Returns a heap-allocated compact JSON string (caller must free()).
 * Set compact_mqtt=true to keep replies <= 1024 UTF-8 bytes for eh_message_send().
 */
char *probe_api_dispatch(const char *json_in, bool compact_mqtt);

/* Convenience status serializer (caller must free()). */
char *probe_api_status_json(void);

#ifdef __cplusplus
}
#endif
