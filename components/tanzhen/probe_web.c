// SPDX-License-Identifier: MIT
#include "probe_web.h"
#include "probe_web_html.h"
#include "probe_api.h"
#include "probe_engine.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_http_server.h"
#include "esp_log.h"

static const char *TAG = "probe_web";
static httpd_handle_t s_httpd = NULL;

static esp_err_t send_json_reply(httpd_req_t *req, const char *json, int status_code)
{
    if (status_code == 400) httpd_resp_set_status(req, "400 Bad Request");
    else if (status_code == 500) httpd_resp_set_status(req, "500 Internal Server Error");
    else httpd_resp_set_status(req, "200 OK");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json ? json : "{\"ok\":false}");
}

static esp_err_t handle_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, PROBE_WEB_HTML, (ssize_t)strlen(PROBE_WEB_HTML));
}

static esp_err_t handle_status(httpd_req_t *req)
{
    char *json = probe_api_status_json();
    esp_err_t err = send_json_reply(req, json, 200);
    free(json);
    return err;
}

static esp_err_t handle_logs(httpd_req_t *req)
{
    uint64_t after = 0;
    uint32_t limit = 4096;
    char qbuf[128];
    if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK) {
        char val[32];
        if (httpd_query_key_value(qbuf, "after", val, sizeof(val)) == ESP_OK) {
            after = strtoull(val, NULL, 10);
        }
        if (httpd_query_key_value(qbuf, "limit", val, sizeof(val)) == ESP_OK) {
            limit = (uint32_t)strtoul(val, NULL, 10);
        }
    }
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "{\"op\":\"logs\",\"after\":%llu,\"limit\":%u}",
             (unsigned long long)after, (unsigned)limit);
    char *resp = probe_api_dispatch(cmd, false);
    esp_err_t err = send_json_reply(req, resp, 200);
    free(resp);
    return err;
}

static esp_err_t handle_cmd(httpd_req_t *req)
{
    size_t len = req->content_len;
    if (len == 0 || len > 16384) {
        return send_json_reply(req, "{\"ok\":false,\"error\":\"invalid body length\"}", 400);
    }
    char *body = (char *)malloc(len + 1);
    if (!body) {
        return send_json_reply(req, "{\"ok\":false,\"error\":\"out of memory\"}", 500);
    }
    size_t got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, body + got, len - got);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            free(body);
            return ESP_FAIL;
        }
        got += (size_t)r;
    }
    body[len] = '\0';

    char *resp = probe_api_dispatch(body, false);
    free(body);
    esp_err_t err = send_json_reply(req, resp, 200);
    free(resp);
    return err;
}

static int raw_upload_read_cb(uint8_t *buf, size_t len, void *ctx)
{
    httpd_req_t *req = (httpd_req_t *)ctx;
    for (;;) {
        int r = httpd_req_recv(req, (char *)buf, len);
        if (r != HTTPD_SOCK_ERR_TIMEOUT) return r;
    }
}

/* Raw binary upload from browser/curl: POST /api/flash/raw?offset=0x0&reset=1&label=app.bin */
static esp_err_t handle_flash_raw(httpd_req_t *req)
{
    size_t total = req->content_len;
    if (total == 0 || total > 4 * 1024 * 1024) {
        return send_json_reply(req, "{\"ok\":false,\"error\":\"binary size must be 1B..4MB\"}", 400);
    }

    uint32_t offset = 0;
    bool reset_after = true;
    char label[48] = "upload.bin";
    char qbuf[192];
    if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK) {
        char val[48];
        if (httpd_query_key_value(qbuf, "offset", val, sizeof(val)) == ESP_OK) {
            offset = (uint32_t)strtoul(val, NULL, 0);
        }
        if (httpd_query_key_value(qbuf, "reset", val, sizeof(val)) == ESP_OK) {
            reset_after = (strcmp(val, "0") != 0 && strcmp(val, "false") != 0);
        }
        if (httpd_query_key_value(qbuf, "label", val, sizeof(val)) == ESP_OK && val[0]) {
            snprintf(label, sizeof(label), "%s", val);
        }
    }

    /* With PSRAM (StickS3, XIAO), buffering up to 4MB keeps HTTP receive fast and reliable.
     * Without PSRAM (Cardputer-Adv), the image is written to the target as it arrives. */
    char err[128] = "";
    int rc;
    uint8_t *buf = (uint8_t *)probe_hal_alloc_large(total);
    if (buf) {
        size_t got = 0;
        while (got < total) {
            int r = httpd_req_recv(req, (char *)(buf + got), total - got);
            if (r <= 0) {
                if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
                free(buf);
                return ESP_FAIL;
            }
            got += (size_t)r;
        }
        rc = probe_engine_flash_buffer(offset, buf, total, true, NULL, label, reset_after, err, sizeof(err));
        free(buf);
    } else {
        rc = probe_engine_flash_reader(offset, total, raw_upload_read_cb, req, true, label, reset_after,
                                       err, sizeof(err));
    }

    char out[256];
    if (rc == 0) {
        snprintf(out, sizeof(out), "{\"ok\":true,\"op\":\"flash_raw\",\"offset\":%u,\"bytes\":%u}",
                 (unsigned)offset, (unsigned)total);
        return send_json_reply(req, out, 200);
    }
    snprintf(out, sizeof(out), "{\"ok\":false,\"op\":\"flash_raw\",\"error\":\"%s\"}", err);
    return send_json_reply(req, out, 500);
}

esp_err_t probe_web_start(uint16_t port)
{
    if (s_httpd) return ESP_OK;

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = port ? port : 80;
    cfg.stack_size = 10240;
    cfg.max_uri_handlers = 8;
    cfg.recv_wait_timeout = 30;
    cfg.send_wait_timeout = 30;

    esp_err_t err = httpd_start(&s_httpd, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }

    static const httpd_uri_t uris[] = {
        {.uri = "/",              .method = HTTP_GET,  .handler = handle_index},
        {.uri = "/api/status",    .method = HTTP_GET,  .handler = handle_status},
        {.uri = "/api/logs",      .method = HTTP_GET,  .handler = handle_logs},
        {.uri = "/api/cmd",       .method = HTTP_POST, .handler = handle_cmd},
        {.uri = "/api/flash/raw", .method = HTTP_POST, .handler = handle_flash_raw},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); ++i) {
        httpd_register_uri_handler(s_httpd, &uris[i]);
    }
    ESP_LOGI(TAG, "Web console listening on port %u", (unsigned)cfg.server_port);
    return ESP_OK;
}

void probe_web_stop(void)
{
    if (s_httpd) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }
}
