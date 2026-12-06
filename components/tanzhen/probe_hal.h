// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PROBE_CANVAS_W 240
#define PROBE_CANVAS_H 135

/* RGB565 pre-swapped for SPI ST7789 transmission (and decoded consistently in sim). LCD boards only. */
#define PROBE_RGB565(r, g, b) \
    ((uint16_t)(__builtin_bswap16((((uint16_t)(r) & 0xF8U) << 8) | (((uint16_t)(g) & 0xFCU) << 3) | ((uint16_t)(b) >> 3))))

/* The canvas holds 8-bit indices into probe_palette[] instead of RGB565 pixels. The UI uses a
 * fixed 15-colour palette, so the picture is identical, and the 240x135 canvas takes 32 KB
 * instead of 64 KB. Boards without PSRAM (Cardputer-Adv) need that RAM for the TLS handshake
 * of a flash_url download next to MQTT and the esphub.sh tunnel. */
typedef uint8_t probe_px_t;
#define PROBE_PALETTE_SIZE 16
extern const uint16_t probe_palette[PROBE_PALETTE_SIZE]; /* PROBE_RGB565 values */
#define PROBE_PX_TO_RGB565(px) (probe_palette[(px) & (PROBE_PALETTE_SIZE - 1)])

/* Default control pins are per board (probe_board_info_t.default_*_pin): they keep clear of
 * strapping pins, UART0 (GPIO43/44, which carry ROM boot output) and on-board peripherals. */
#define PROBE_DEFAULT_BAUD     115200
#define PROBE_DEFAULT_FLASH_BAUD 460800
#define PROBE_MIN_FLASH_BATTERY_PCT 30

/* Static description of the board the firmware was built for (Kconfig TANZHEN_BOARD). */
typedef struct {
    const char *id;          /* EspHub board ID, e.g. "m5stack/sticks3" */
    const char *name;        /* Human-readable board name */
    const char *pin_header;  /* Where the control pins are exposed, e.g. "Hat2 + Grove" */
    const char *pin_hint;    /* Allowed GPIOs (with silkscreen labels) for the Web Console */
    bool has_display;        /* 240x135 canvas is shown on an LCD */
    bool has_battery;        /* Battery telemetry (and the low-battery flash lock) is available */
    bool has_ext5v;          /* Switchable EXT_5V output rail is available */
    int default_tx_pin;      /* -> Target RX0 */
    int default_rx_pin;      /* <- Target TX0 */
    int default_rst_pin;     /* -> Target RST/EN (via open-drain / NPN / opto) */
    int default_boot_pin;    /* -> Target BOOT (via open-drain / NPN / opto) */
    int default_pwr_pin;     /* -> Target POWER key opto / external load switch */
    const char *page_key;    /* Key that cycles LCD pages (LCD boards), e.g. "KEY1" */
    const char *wiring_title;   /* LCD wiring page header, e.g. "HAT2 PINS" */
    const char *wiring_caption; /* LCD wiring page caption, e.g. "StickS3 Hat2 -> Target" */
    const char *gnd_label;      /* Header pin carrying GND, e.g. "P1" */
} probe_board_info_t;

typedef struct {
    bool valid;
    uint16_t vbat_mv;
    uint16_t vin_mv;
    uint8_t percent;
    bool charging;
    bool usb_powered;
    bool flash_allowed;
} probe_battery_info_t;

typedef struct {
    int tx_pin;
    int rx_pin;
    int rst_pin;
    int boot_pin;
    int pwr_pin;             /* -1 if unused */
    uint32_t console_baud;   /* Default 115200 */
    uint32_t flash_baud;     /* Default 460800 (up to 921600) */
    bool rst_active_low;     /* true: pull low (open-drain) to assert reset; false: drive high (NPN/opto input) */
    bool boot_active_low;    /* true: pull low (open-drain) to assert boot; false: drive high (NPN/opto input) */
    bool pwr_active_high;    /* true: drive high to press power opto / turn on switch */
    uint16_t reset_hold_ms;  /* Default 100 ms */
    uint16_t boot_hold_ms;   /* Default 60 ms */
} probe_pin_config_t;

typedef struct {
    bool wifi_connected;
    bool hub_connected;
    bool tunnel_active;
    bool ext_5v_enabled;
    char ip_addr[20];
    char ssid[36];
} probe_net_info_t;

/* Callback invoked for each streamed chunk from HTTP download. Return 0 to continue, <0 to abort. */
typedef int (*probe_http_chunk_cb_t)(const uint8_t *data, size_t len, int total_len, void *ctx);

/* Platform HAL. Common ESP-IDF parts live in probe_hal_esp32.c; board parts (display, keys,
 * battery, EXT_5V, allowed pins, status indicator) in probe_board_<board>.c. A host build can
 * provide probe_hal_sim.c instead. */
int probe_hal_init(void);
int probe_hal_board_init(void); /* Board layer init, called by probe_hal_init(). */
/* Called first in app_main(): reboots into EspHub Bootloader if the board's recovery key is held. */
void probe_hal_check_bootloader_key(void);
const probe_board_info_t *probe_hal_board(void);
uint64_t probe_hal_millis(void);
void probe_hal_delay_ms(uint32_t ms);

/* Safe exposed GPIO validation for the current board (see probe_board_info_t.pin_hint). */
bool probe_hal_pin_allowed(int gpio);
/* Short header label of an exposed GPIO (e.g. "P2", "E12", "D4", "GRV"), "" if unknown. */
const char *probe_hal_pin_label(int gpio);

/* Target UART + control GPIO operations. */
int probe_hal_target_configure(const probe_pin_config_t *cfg);
int probe_hal_uart_set_baud(uint32_t baud);
int probe_hal_uart_write(const uint8_t *data, size_t len, uint32_t timeout_ms);
int probe_hal_uart_read(uint8_t *buf, size_t len, uint32_t timeout_ms);
void probe_hal_uart_flush_rx(void);
void probe_hal_uart_set_hiz(bool hiz);

/* Asserted=true means "button/signal active" (polarity applied per cfg). */
void probe_hal_set_rst(bool asserted);
void probe_hal_set_boot(bool asserted);
void probe_hal_set_pwr(bool asserted);
bool probe_hal_get_rst(void);
bool probe_hal_get_boot(void);
bool probe_hal_get_pwr(void);

/* EXT_5V output control (StickS3 M5PM1 boost, default OFF for safety; returns -1 if unavailable). */
int probe_hal_set_ext5v(bool enabled);
bool probe_hal_get_ext5v(void);

/* Persistent pin config load/save (NVS on ESP32, memory/file in sim). */
int probe_hal_config_load(probe_pin_config_t *cfg);
int probe_hal_config_save(const probe_pin_config_t *cfg);

/* HTTP(S) streaming download for flash_url / flash_plan. Delivers the body from byte
 * start_offset on: it asks for a Range and, if the server ignores it (200), discards the
 * first start_offset bytes itself. total_len passed to cb is always the full body length. */
int probe_hal_http_stream(const char *url,
                          const char *auth_header,
                          size_t start_offset,
                          probe_http_chunk_cb_t cb,
                          void *ctx,
                          int *out_status_code,
                          size_t *out_bytes_read);

/* SHA-256 helper (mbedtls on ESP32, pure C / openssl in sim). */
typedef struct {
    uint64_t opaque[32];
} probe_sha256_ctx_t;

void probe_hal_sha256_init(probe_sha256_ctx_t *ctx);
void probe_hal_sha256_update(probe_sha256_ctx_t *ctx, const uint8_t *data, size_t len);
void probe_hal_sha256_final(probe_sha256_ctx_t *ctx, uint8_t out32[32]);

/* Display & buttons (240x135 RGB565 landscape canvas; NULL canvas / no-ops on headless boards). */
probe_px_t *probe_hal_canvas(void);
void probe_hal_present(void);
void probe_hal_toggle_flip(void);
bool probe_hal_key1_pressed(void);
bool probe_hal_key2_pressed(void);

/* Status indicator, called every ~40 ms from the app loop (LED on headless boards, no-op otherwise). */
void probe_hal_indicate(bool online, bool busy, bool error);

/* Network / EspHub status, battery telemetry, and event reporting. */
void probe_hal_get_net_info(probe_net_info_t *out);
void probe_hal_get_battery(probe_battery_info_t *out);

/* Low-battery flash lock policy, shared by every board: flashing / erasing is only blocked while the
 * probe runs on battery below PROBE_MIN_FLASH_BATTERY_PCT. External (USB) power or an unreadable
 * battery never blocks it. */
static inline bool probe_battery_flash_allowed(const probe_battery_info_t *b)
{
    return !b->valid || b->usb_powered || b->percent >= PROBE_MIN_FLASH_BATTERY_PCT;
}
uint8_t probe_battery_mv_to_pct(uint16_t mv);
void probe_hal_emit_event(const char *name, const char *json);

/* Mutex for thread-safe engine/log access. */
void probe_hal_lock(void);
void probe_hal_unlock(void);

/* Memory diagnostics reported by `status`. Stack minimums are the lowest free stack (bytes) seen
 * after API requests on the MQTT worker and on other callers (httpd); -1 until measured. */
typedef struct {
    int stack_min_mqtt;
    int stack_min_web;
    uint32_t heap_free;
    uint32_t heap_min_free;
    uint32_t heap_largest; /* Largest free internal block: TLS records need ~16.7 KB contiguous */
} probe_mem_stats_t;
/* Call after handling an API request: records the calling task's stack high-water mark. */
void probe_hal_note_task_stack(void);
void probe_hal_get_mem_stats(probe_mem_stats_t *out);

/* esphub.sh tunnel for the web console, enabled once at boot. Returns 0 when enabled. */
int probe_hal_tunnel_start(uint16_t local_port);
/* Call periodically: re-enables a tunnel that a download paused but could not restore yet. */
void probe_hal_tunnel_poll(void);

/* Large buffer allocator: PSRAM only, NULL on boards without PSRAM (callers fall back to a
 * smaller internal-RAM buffer or a streaming path). */
void *probe_hal_alloc_large(size_t size);

#ifdef __cplusplus
}
#endif
