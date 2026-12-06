// SPDX-License-Identifier: MIT
#include "probe_hal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/uart.h"
#include "eh_agent.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "sdkconfig.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include "nvs.h"

static const char *TAG = "probe_hal";

#define TARGET_UART_NUM UART_NUM_1

#define NVS_PROBE_NS   "esp_probe" /* Kept from ESP Probe so saved pin configs survive updates */
#define NVS_PROBE_PINS "pins_v1"

static SemaphoreHandle_t s_lock;
static probe_pin_config_t s_cfg;
static bool s_uart_installed = false;
static bool s_rst_state = false;
static bool s_boot_state = false;
static bool s_pwr_state = false;

int probe_hal_init(void)
{
    s_lock = xSemaphoreCreateRecursiveMutex();
    if (!s_lock) return -1;
    if (probe_hal_board_init() != 0) {
        ESP_LOGE(TAG, "board init failed (%s)", probe_hal_board()->name);
        return -1;
    }
    return 0;
}

uint64_t probe_hal_millis(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000ULL);
}

void probe_hal_delay_ms(uint32_t ms)
{
    vTaskDelay(pdMS_TO_TICKS(ms));
}

static void configure_ctrl_gpio(int pin, bool active_low, bool asserted)
{
    if (pin < 0) return;
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << pin,
        .mode = active_low ? GPIO_MODE_OUTPUT_OD : GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    int level = active_low ? (asserted ? 0 : 1) : (asserted ? 1 : 0);
    gpio_set_level((gpio_num_t)pin, level);
}

int probe_hal_target_configure(const probe_pin_config_t *cfg)
{
    if (!cfg) return -1;
    s_cfg = *cfg;

    if (s_uart_installed) {
        uart_driver_delete(TARGET_UART_NUM);
        s_uart_installed = false;
    }

    uart_config_t ucfg = {
        .baud_rate = (int)cfg->console_baud,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    if (uart_driver_install(TARGET_UART_NUM, 8192, 4096, 0, NULL, 0) != ESP_OK) return -1;
    if (uart_param_config(TARGET_UART_NUM, &ucfg) != ESP_OK) return -1;
    if (uart_set_pin(TARGET_UART_NUM, cfg->tx_pin, cfg->rx_pin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK) {
        return -1;
    }
    s_uart_installed = true;

    s_rst_state = false;
    s_boot_state = false;
    s_pwr_state = false;
    configure_ctrl_gpio(cfg->rst_pin, cfg->rst_active_low, false);
    configure_ctrl_gpio(cfg->boot_pin, cfg->boot_active_low, false);
    if (cfg->pwr_pin >= 0) {
        configure_ctrl_gpio(cfg->pwr_pin, !cfg->pwr_active_high, false);
    }
    return 0;
}

int probe_hal_uart_set_baud(uint32_t baud)
{
    if (!s_uart_installed) return -1;
    return uart_set_baudrate(TARGET_UART_NUM, baud) == ESP_OK ? 0 : -1;
}

int probe_hal_uart_write(const uint8_t *data, size_t len, uint32_t timeout_ms)
{
    if (!s_uart_installed) return -1;
    int wr = uart_write_bytes(TARGET_UART_NUM, (const char *)data, len);
    if (wr > 0 && timeout_ms > 0) {
        uart_wait_tx_done(TARGET_UART_NUM, pdMS_TO_TICKS(timeout_ms));
    }
    return wr;
}

int probe_hal_uart_read(uint8_t *buf, size_t len, uint32_t timeout_ms)
{
    if (!s_uart_installed) return -1;
    return uart_read_bytes(TARGET_UART_NUM, buf, len, pdMS_TO_TICKS(timeout_ms));
}

void probe_hal_uart_flush_rx(void)
{
    if (s_uart_installed) {
        uart_flush_input(TARGET_UART_NUM);
    }
}

void probe_hal_uart_set_hiz(bool hiz)
{
    if (hiz) {
        if (s_uart_installed) {
            uart_driver_delete(TARGET_UART_NUM);
            s_uart_installed = false;
        }
        gpio_config_t io = {
            .pin_bit_mask = (1ULL << s_cfg.tx_pin) | (1ULL << s_cfg.rx_pin),
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&io);
    } else if (!s_uart_installed) {
        probe_hal_target_configure(&s_cfg);
    }
}

void probe_hal_set_rst(bool asserted)
{
    s_rst_state = asserted;
    int level = s_cfg.rst_active_low ? (asserted ? 0 : 1) : (asserted ? 1 : 0);
    gpio_set_level((gpio_num_t)s_cfg.rst_pin, level);
}

void probe_hal_set_boot(bool asserted)
{
    s_boot_state = asserted;
    int level = s_cfg.boot_active_low ? (asserted ? 0 : 1) : (asserted ? 1 : 0);
    gpio_set_level((gpio_num_t)s_cfg.boot_pin, level);
}

void probe_hal_set_pwr(bool asserted)
{
    if (s_cfg.pwr_pin < 0) return;
    s_pwr_state = asserted;
    int level = s_cfg.pwr_active_high ? (asserted ? 1 : 0) : (asserted ? 0 : 1);
    gpio_set_level((gpio_num_t)s_cfg.pwr_pin, level);
}

bool probe_hal_get_rst(void)  { return s_rst_state; }
bool probe_hal_get_boot(void) { return s_boot_state; }
bool probe_hal_get_pwr(void)  { return s_pwr_state; }

int probe_hal_config_load(probe_pin_config_t *cfg)
{
    nvs_handle_t h;
    if (nvs_open(NVS_PROBE_NS, NVS_READONLY, &h) != ESP_OK) return -1;
    size_t sz = sizeof(*cfg);
    esp_err_t err = nvs_get_blob(h, NVS_PROBE_PINS, cfg, &sz);
    nvs_close(h);
    return (err == ESP_OK && sz == sizeof(*cfg)) ? 0 : -1;
}

int probe_hal_config_save(const probe_pin_config_t *cfg)
{
    nvs_handle_t h;
    if (nvs_open(NVS_PROBE_NS, NVS_READWRITE, &h) != ESP_OK) return -1;
    esp_err_t err = nvs_set_blob(h, NVS_PROBE_PINS, cfg, sizeof(*cfg));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK ? 0 : -1;
}

static bool tunnel_pause_for_download(void);
static void tunnel_resume_after_download(bool paused);

static int http_stream_impl(const char *url,
                            const char *auth_header,
                            size_t start_offset,
                            probe_http_chunk_cb_t cb,
                            void *ctx,
                            int *out_status_code,
                            size_t *out_bytes_read)
{
    esp_http_client_config_t hcfg = {
        .url = url,
        .timeout_ms = 30000,
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .max_redirection_count = 4,
    };
    esp_http_client_handle_t client = esp_http_client_init(&hcfg);
    if (!client) return -1;

    if (auth_header && auth_header[0]) {
        esp_http_client_set_header(client, "Authorization", auth_header);
    }
    if (start_offset > 0) {
        char range[32];
        snprintf(range, sizeof(range), "bytes=%u-", (unsigned)start_offset);
        esp_http_client_set_header(client, "Range", range);
    }

    int rc = -1;
    size_t total_read = 0;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        int content_len = (int)esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        if (out_status_code) *out_status_code = status;
        /* 206: the body starts at start_offset. 200: the server ignored the Range, skip ahead. */
        size_t skip = (status == 206) ? 0 : start_offset;
        int full_len = content_len;
        if (status == 206 && content_len >= 0) full_len = content_len + (int)start_offset;
        if (status >= 200 && status < 300) {
            uint8_t *buf = (uint8_t *)malloc(4096);
            if (buf) {
                rc = 0;
                for (;;) {
                    int n = esp_http_client_read(client, (char *)buf, 4096);
                    if (n < 0) {
                        rc = -1;
                        break;
                    }
                    if (n == 0) break;
                    total_read += (size_t)n;
                    const uint8_t *p = buf;
                    size_t len = (size_t)n;
                    if (skip > 0) {
                        size_t s = skip < len ? skip : len;
                        p += s;
                        len -= s;
                        skip -= s;
                    }
                    if (len > 0 && cb && cb(p, len, full_len, ctx) != 0) {
                        rc = -1;
                        break;
                    }
                }
                free(buf);
            }
        }
        esp_http_client_close(client);
    }
    esp_http_client_cleanup(client);
    if (out_bytes_read) *out_bytes_read = total_read;
    return rc;
}

void probe_hal_sha256_init(probe_sha256_ctx_t *ctx)
{
    _Static_assert(sizeof(mbedtls_sha256_context) <= sizeof(ctx->opaque),
                   "probe_sha256_ctx_t opaque buffer too small");
    mbedtls_sha256_context *m = (mbedtls_sha256_context *)ctx->opaque;
    mbedtls_sha256_init(m);
    mbedtls_sha256_starts(m, 0);
}

void probe_hal_sha256_update(probe_sha256_ctx_t *ctx, const uint8_t *data, size_t len)
{
    mbedtls_sha256_context *m = (mbedtls_sha256_context *)ctx->opaque;
    mbedtls_sha256_update(m, data, len);
}

void probe_hal_sha256_final(probe_sha256_ctx_t *ctx, uint8_t out32[32])
{
    mbedtls_sha256_context *m = (mbedtls_sha256_context *)ctx->opaque;
    mbedtls_sha256_finish(m, out32);
    mbedtls_sha256_free(m);
}

void probe_hal_get_net_info(probe_net_info_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->hub_connected = eh_connected();
    out->tunnel_active = eh_tunnel_active();
    out->ext_5v_enabled = probe_hal_get_ext5v();

    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta) {
        esp_netif_ip_info_t ip;
        if (esp_netif_get_ip_info(sta, &ip) == ESP_OK && ip.ip.addr != 0) {
            out->wifi_connected = true;
            snprintf(out->ip_addr, sizeof(out->ip_addr), IPSTR, IP2STR(&ip.ip));
        }
    }
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        snprintf(out->ssid, sizeof(out->ssid), "%s", (const char *)ap.ssid);
    }
}

void probe_hal_emit_event(const char *name, const char *json)
{
    eh_event(name, json);
}

void probe_hal_lock(void)
{
    if (s_lock) xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
}

void probe_hal_unlock(void)
{
    if (s_lock) xSemaphoreGiveRecursive(s_lock);
}

static int s_stack_min_mqtt = -1;
static int s_stack_min_web = -1;

void probe_hal_note_task_stack(void)
{
    /* ESP-IDF FreeRTOS reports the high-water mark in bytes (StackType_t is uint8_t). */
    const int free_now = (int)uxTaskGetStackHighWaterMark(NULL);
    const char *name = pcTaskGetName(NULL);
    int *slot = (name && strcmp(name, "probe_mqtt") == 0) ? &s_stack_min_mqtt : &s_stack_min_web;
    probe_hal_lock();
    if (*slot < 0 || free_now < *slot) *slot = free_now;
    probe_hal_unlock();
}

void probe_hal_get_mem_stats(probe_mem_stats_t *out)
{
    if (!out) return;
    probe_hal_lock();
    out->stack_min_mqtt = s_stack_min_mqtt;
    out->stack_min_web = s_stack_min_web;
    probe_hal_unlock();
    out->heap_free = (uint32_t)esp_get_free_heap_size();
    out->heap_min_free = (uint32_t)esp_get_minimum_free_heap_size();
    out->heap_largest = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

static eh_tunnel_config_t s_tunnel_cfg;
static bool s_tunnel_enabled;         /* Tunnel is configured (enabled at boot) */
static bool s_tunnel_resume_pending;  /* Paused for a download, not restored yet */
static bool s_download_active;
static uint64_t s_tunnel_retry_ms;
/* Own lock, not probe_hal_lock(): eh_tunnel_disable() waits for the tunnel task, which may be
 * proxying a web request whose handler needs probe_hal_lock(). */
static SemaphoreHandle_t s_tunnel_lock;
#define TUNNEL_RETRY_MS 30000U
#define TUNNEL_MIN_TLS_POOL_BYTES 24576U /* SDK minimum (EH_TUNNEL_MIN_TLS_POOL_BYTES) */

int probe_hal_tunnel_start(uint16_t local_port)
{
#if CONFIG_SPIRAM
    s_tunnel_cfg = EH_TUNNEL_CONFIG_DEFAULT();
    s_tunnel_cfg.max_streams = 3;
#else
    /* No PSRAM (Cardputer-Adv): small stream buffers and a private TLS pool in internal RAM. */
    s_tunnel_cfg = EH_TUNNEL_CONFIG_NO_PSRAM();
#endif
    s_tunnel_cfg.local_port = local_port;
    if (!s_tunnel_lock) s_tunnel_lock = xSemaphoreCreateMutex();
    esp_err_t err = s_tunnel_lock ? eh_tunnel_enable(&s_tunnel_cfg) : ESP_ERR_NO_MEM;
    s_tunnel_enabled = (err == ESP_OK);
    if (!s_tunnel_enabled) {
        ESP_LOGW(TAG, "eh_tunnel_enable failed (%s); LAN HTTP still active", esp_err_to_name(err));
    }
    return s_tunnel_enabled ? 0 : -1;
}

/* Without PSRAM the tunnel keeps ~47 KB of internal RAM reserved (incl. a 32 KB private TLS
 * pool) even while idle. A download's TLS session allocates each incoming record (~16.7 KB
 * contiguous) from the shared heap, and with MQTT up that failed mid-download
 * ("Dynamic Impl: alloc(16749 bytes) failed"). While no tunnel session is open, release the
 * tunnel for the download and enable it again afterwards. Returns true if it was paused. */
static bool tunnel_pause_for_download(void)
{
#if CONFIG_SPIRAM
    return false;
#else
    if (!s_tunnel_enabled || s_tunnel_resume_pending || eh_tunnel_active()) return false;
    if (eh_tunnel_disable() != ESP_OK) return false;
    ESP_LOGI(TAG, "tunnel paused for download (largest free block %u)",
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    return true;
#endif
}

int probe_hal_http_stream(const char *url,
                          const char *auth_header,
                          size_t start_offset,
                          probe_http_chunk_cb_t cb,
                          void *ctx,
                          int *out_status_code,
                          size_t *out_bytes_read)
{
    bool paused = false;
    if (s_tunnel_lock) {
        xSemaphoreTake(s_tunnel_lock, portMAX_DELAY);
        s_download_active = true;
        paused = tunnel_pause_for_download();
        xSemaphoreGive(s_tunnel_lock);
    }
    /* The SDK leaves Wi-Fi in the default modem-sleep mode (WIFI_PS_MIN_MODEM). Through a phone
     * hotspot that held downloads at ~4 KB/s with 30 s stalls, so stay awake while streaming. */
    wifi_ps_type_t prev_ps = WIFI_PS_NONE;
    const bool ps_changed = esp_wifi_get_ps(&prev_ps) == ESP_OK && prev_ps != WIFI_PS_NONE &&
                            esp_wifi_set_ps(WIFI_PS_NONE) == ESP_OK;
    const int rc = http_stream_impl(url, auth_header, start_offset, cb, ctx, out_status_code, out_bytes_read);
    if (ps_changed) esp_wifi_set_ps(prev_ps);
    if (s_tunnel_lock) {
        xSemaphoreTake(s_tunnel_lock, portMAX_DELAY);
        tunnel_resume_after_download(paused);
        s_download_active = false;
        xSemaphoreGive(s_tunnel_lock);
    }
    return rc;
}

/* After a download the heap is often too fragmented for the 32 KB pool (largest free block
 * ~31 KB on Cardputer-Adv), so fall back to the SDK's 24 KB minimum pool. */
static esp_err_t tunnel_enable_with_fallback(void)
{
    esp_err_t err = eh_tunnel_enable(&s_tunnel_cfg);
#if !CONFIG_SPIRAM
    if (err == ESP_ERR_NO_MEM && s_tunnel_cfg.tls_pool_bytes > TUNNEL_MIN_TLS_POOL_BYTES) {
        eh_tunnel_config_t small = s_tunnel_cfg;
        small.tls_pool_bytes = TUNNEL_MIN_TLS_POOL_BYTES;
        err = eh_tunnel_enable(&small);
    }
#endif
    return err;
}

void probe_hal_tunnel_poll(void)
{
    if (!s_tunnel_lock || xSemaphoreTake(s_tunnel_lock, 0) != pdTRUE) return;
    if (s_tunnel_resume_pending && !s_download_active && probe_hal_millis() >= s_tunnel_retry_ms) {
        if (tunnel_enable_with_fallback() == ESP_OK) {
            s_tunnel_resume_pending = false;
            ESP_LOGI(TAG, "tunnel restored after download");
        } else {
            s_tunnel_retry_ms = probe_hal_millis() + TUNNEL_RETRY_MS;
        }
    }
    xSemaphoreGive(s_tunnel_lock);
}

static void tunnel_resume_after_download(bool paused)
{
    if (!paused) return;
    esp_err_t err = tunnel_enable_with_fallback();
    if (err != ESP_OK) {
        s_tunnel_resume_pending = true;
        s_tunnel_retry_ms = probe_hal_millis() + TUNNEL_RETRY_MS;
        ESP_LOGW(TAG, "tunnel re-enable failed (%s); retrying every %us, LAN HTTP still active",
                 esp_err_to_name(err), (unsigned)(TUNNEL_RETRY_MS / 1000U));
    }
}

void *probe_hal_alloc_large(size_t size)
{
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}
