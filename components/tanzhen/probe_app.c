// SPDX-License-Identifier: MIT
#include "probe_api.h"
#include "probe_engine.h"
#include "probe_hal.h"
#include "probe_ui.h"
#include "probe_web.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "eh_agent.h"
#include "esp_log.h"
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "tanzhen";

/* Remote EspHub CLI command: `probe <status|reset|boot|id|otadata|erase|ext5v|wifi|cmd>` */
static int cli_probe_cmd(int argc, char **argv, eh_out_t *out)
{
    if (argc < 2) {
        eh_outf(out, "Usage: probe <status|reset|boot|id|otadata|erase|pwr [ms]|ext5v <0|1>|wifi <scan|status>|cmd <line>>\n");
        return 0;
    }

    char req[512];
    const char *sub = argv[1];
    if (strcmp(sub, "status") == 0) {
        snprintf(req, sizeof(req), "{\"op\":\"status\"}");
    } else if (strcmp(sub, "reset") == 0) {
        snprintf(req, sizeof(req), "{\"op\":\"reset\"}");
    } else if (strcmp(sub, "boot") == 0) {
        snprintf(req, sizeof(req), "{\"op\":\"enter_boot\"}");
    } else if (strcmp(sub, "id") == 0 || strcmp(sub, "probe") == 0) {
        snprintf(req, sizeof(req), "{\"op\":\"probe\"}");
    } else if (strcmp(sub, "otadata") == 0) {
        snprintf(req, sizeof(req), "{\"op\":\"read_otadata\"}");
    } else if (strcmp(sub, "erase") == 0) {
        snprintf(req, sizeof(req), "{\"op\":\"erase_flash\"}");
    } else if (strcmp(sub, "pwr") == 0) {
        unsigned ms = (argc >= 3) ? (unsigned)strtoul(argv[2], NULL, 10) : 300U;
        snprintf(req, sizeof(req), "{\"op\":\"power_press\",\"duration_ms\":%u}", ms);
    } else if (strcmp(sub, "ext5v") == 0 && argc >= 3) {
        snprintf(req, sizeof(req), "{\"op\":\"ext5v\",\"enabled\":%s}",
                 (strcmp(argv[2], "1") == 0 || strcmp(argv[2], "on") == 0) ? "true" : "false");
    } else if (strcmp(sub, "wifi") == 0 && argc >= 3) {
        if (strcmp(argv[2], "scan") == 0) {
            snprintf(req, sizeof(req), "{\"op\":\"eh_wifi\",\"wifi_op\":\"wifi.scan\"}");
        } else if (strcmp(argv[2], "status") == 0) {
            snprintf(req, sizeof(req), "{\"op\":\"eh_wifi\",\"wifi_op\":\"wifi.status\"}");
        } else {
            eh_outf(out, "Usage: probe wifi <scan|status>\n");
            return 1;
        }
    } else if (strcmp(sub, "cmd") == 0 && argc >= 3) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "op", "serial_cmd");
        cJSON_AddStringToObject(o, "line", argv[2]);
        char *s = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        char *resp = probe_api_dispatch(s ? s : "{}", true);
        free(s);
        eh_outf(out, "%s\n", resp ? resp : "{}");
        free(resp);
        return 0;
    } else {
        eh_outf(out, "Unknown probe subcommand: %s\n", sub);
        return 1;
    }

    char *resp = probe_api_dispatch(req, true);
    eh_outf(out, "%s\n", resp ? resp : "{}");
    free(resp);
    return 0;
}

/* Worker task servicing EspHub MQTT JSON messages (`devices_send`) + target UART polling. */
static void probe_mqtt_task(void *arg)
{
    (void)arg;
    for (;;) {
        probe_engine_poll_uart();

        char *env_str = eh_message_receive();
        if (env_str) {
            cJSON *env = cJSON_Parse(env_str);
            free(env_str);
            if (cJSON_IsObject(env)) {
                const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(env, "id"));
                const cJSON *payload = cJSON_GetObjectItemCaseSensitive(env, "payload");
                if (cJSON_IsObject(payload)) {
                    char *payload_str = cJSON_PrintUnformatted(payload);
                    if (payload_str) {
                        char *reply = probe_api_dispatch(payload_str, true);
                        free(payload_str);
                        if (reply) {
                            eh_message_send(reply, (id && strlen(id) == 36) ? id : NULL);
                            free(reply);
                        }
                    }
                }
            }
            cJSON_Delete(env);
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void tanzhen_main(void)
{
    if (probe_hal_init() != 0) {
        ESP_LOGE(TAG, "probe_hal_init failed");
        return;
    }
    if (probe_engine_init() != 0) {
        ESP_LOGE(TAG, "probe_engine_init failed");
        return;
    }

    eh_cmd_register("probe", "Control target ESP32 via GPIO/UART (status|reset|boot|id|otadata|erase|pwr|ext5v|wifi|cmd)", cli_probe_cmd);

    if (probe_web_start(80) == ESP_OK) {
#if CONFIG_SPIRAM
        eh_tunnel_config_t tcfg = EH_TUNNEL_CONFIG_DEFAULT();
        tcfg.max_streams = 3;
#else
        /* No PSRAM (Cardputer-Adv): small stream buffers and a private TLS pool in internal RAM. */
        eh_tunnel_config_t tcfg = EH_TUNNEL_CONFIG_NO_PSRAM();
#endif
        tcfg.local_port = 80;
        esp_err_t terr = eh_tunnel_enable(&tcfg);
        if (terr != ESP_OK) {
            ESP_LOGW(TAG, "eh_tunnel_enable failed (%s); LAN HTTP still active", esp_err_to_name(terr));
        }
    }

    /* 12 KB: flash_url/flash_plan run the HTTPS client (TLS handshake) on this task. Large
     * buffers are heap-allocated; `status` reports mem.stack_min_mqtt to check the headroom. */
    xTaskCreatePinnedToCore(probe_mqtt_task, "probe_mqtt", 12288, NULL, 5, NULL, 1);

    const probe_board_info_t *board = probe_hal_board();
    ESP_LOGI(TAG, "Tanzhen running on %s", board->name);

    probe_ui_page_t page = PROBE_UI_PAGE_STATUS;
    bool prev_k1 = false;
    bool prev_k2 = false;
    bool online = false;
    bool busy = false;
    bool failed = false;
    uint64_t last_draw = 0;

    for (;;) {
        bool k1 = probe_hal_key1_pressed();
        bool k2 = probe_hal_key2_pressed();

        if (k1 && !prev_k1) {
            page = (probe_ui_page_t)(((int)page + 1) % PROBE_UI_PAGE_COUNT);
            last_draw = 0;
        }
        if (k2 && !prev_k2) {
            probe_hal_toggle_flip();
            last_draw = 0;
        }
        prev_k1 = k1;
        prev_k2 = k2;

        uint64_t now = probe_hal_millis();
        if (now - last_draw >= 250) {
            last_draw = now;
            probe_status_t st;
            probe_engine_get_status(&st);
            online = st.net.wifi_connected && st.net.hub_connected;
            busy = st.progress.active;
            failed = st.state == PROBE_STATE_ERROR;
            if (board->has_display) {
                probe_ui_page_t active_page = st.progress.active ? PROBE_UI_PAGE_FLASH : page;
                probe_ui_render(probe_hal_canvas(), &st, active_page);
                probe_hal_present();
            }
        }
        probe_hal_indicate(online, busy, failed);
        vTaskDelay(pdMS_TO_TICKS(40));
    }
}
